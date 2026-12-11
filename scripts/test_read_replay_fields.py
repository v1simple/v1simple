"""Focused reader checks; the retained recordings supply the real negative control."""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

import numpy as np
from PIL import Image

from bench import read_replay_fields as reader
from bench.camera_artifacts import build_capture_manifest
from bench.read_replay_fields import CARD_TEMPLATES, read_pixels, secondary_identities


class ReadReplayFieldsTest(unittest.TestCase):
    def test_frequency_template_ties_keep_reverse_lexical_choice_and_input_pixels(self):
        image = np.zeros((720, 1280, 3), dtype=np.uint8)
        image[382:413, 482:640] = 240
        original = image.copy()
        templates = {character: np.ones((24, 16), dtype=bool) for character in "0123456789."}
        with mock.patch.dict(reader.CARD_TEMPLATES, templates):
            self.assertEqual(reader.read_card_frequency(image, 0), (True, "99.999"))
        np.testing.assert_array_equal(image, original)

    @staticmethod
    def radar_frame():
        image = np.zeros((720, 1280, 3), dtype=np.uint8)
        orange = (240, 100, 40)

        def digit(character, x, y):
            # Independent segment drawing: top, middle, bottom, then the sides.
            segments = {"1": (4, 6), "2": (0, 1, 2, 4, 5),
                        "3": (0, 1, 2, 4, 6), "4": (1, 3, 4, 6),
                        "5": (0, 1, 2, 3, 6), "0": (0, 2, 3, 4, 5, 6)}
            rectangles = ((0, 8, 0, 40), (32, 40, 0, 40), (64, 72, 0, 40),
                          (8, 32, 0, 8), (8, 32, 32, 40),
                          (40, 64, 0, 8), (40, 64, 32, 40))
            for index in segments[character]:
                y0, y1, x0, x1 = rectangles[index]
                image[y + y0:y + y1, x + x0:x + x1] = orange

        for character, x in zip("24150", (465, 520, 600, 660, 715)):
            digit(character, x, 280)
        image[342:352, 580:590] = orange
        digit("3", 250, 195)
        image[335:375, 335:390] = (240, 240, 240)  # K field.
        image[210:285, 1030:1150] = orange  # FRONT field.
        for index, character in enumerate("MRCT"):
            x = 460 + 19 * index
            image[385:409, x:x + 16][CARD_TEMPLATES[character]] = (200, 40, 170)
        image[393:401, 424:444] = (240, 240, 240)
        return image

    @staticmethod
    def camera_pose(image, scale=1., dx=0, dy=0):
        moved = np.asarray(Image.fromarray(image).transform(
            (1280, 720), Image.Transform.AFFINE,
            (1 / scale, 0, -dx / scale, 0, 1 / scale, -dy / scale),
            resample=Image.Resampling.BILINEAR))
        x, y, width, height = reader.READER_REFERENCE_CROP
        registration = {"result": "PASS", "transform": {
            "kind": "dynamic_similarity",
            "crop_fractions": [scale * x + dx / 1280, scale * y + dy / 720,
                               scale * width, scale * height]}}
        return moved, registration

    def make_run(self, run, registration, *, declared=False):
        camera = run / "camera"
        camera.mkdir()
        (run / "window_result.json").write_text(json.dumps({
            "result": "COMPLETE", "runtime_qualification": {"status": "qualified"},
            "camera": {"result": "CAPTURED", "capture_id": "fixture",
                       "video_timing_verification_result": {"status": "verified"}},
            "git_sha": "fixture", "runtime_identity": {"image_id": "fixture"},
            "artifacts": {}}))
        expected = {"alerts": [
            {"priority": True, "band": "k", "frequencyMHz": 24150, "direction": "FRONT"},
            {"priority": False, "band": "k", "frequencyMHz": 24125,
             "direction": "SIDE", "photoType": 1}],
            "muted": False, "bogeyCounterChar": "3", "bandBlink": False, "arrowBlink": False}
        (run / "replay_stimulus.ndjson").write_text("".join(json.dumps({
            "stimulusSequence": index, "requestedHostMonotonicNs": 1_000_000_000,
            "expected": expected}) + "\n" for index in range(1, 4)))
        (camera / "frame_timing.ndjson").write_text("".join(json.dumps({
            "status": "written", "host_capture_ns": when,
            "video_pts_value": when, "video_pts_timescale": 1_000_000_000}) + "\n"
            for when in (1_000_000_000, 1_180_000_000)))
        (camera / "camera_preflight.json").write_text(json.dumps({
            "kind": "bench_camera_preflight", "result": "PASS", "registration": registration}))
        (camera / "evidence_fixture.mov").touch()
        if declared:
            result = {"result": "CAPTURED", "video": "evidence_fixture.mov",
                      "frame_timing": "frame_timing.ndjson",
                      "video_timing_verification_result": {"status": "verified"}}
            (camera / result["video"]).write_bytes(b"fixture video")
            for field in ("video_timing_verification", "session_start_still", "bright_still", "dim_still"):
                result[field] = field + ".fixture"
                (camera / result[field]).write_bytes(b"fixture")
            manifest = build_capture_manifest(camera_dir=camera, camera_result=result, suite="replay")
            self.publish_manifest(run, manifest)
        self.publish_display_contract(run)
        return run

    @staticmethod
    def publish_manifest(run, manifest):
        # Re-sign explicitly changed fixture ownership, just as the producer does.
        identity = json.dumps(manifest["identity"], ensure_ascii=True, allow_nan=False,
                              sort_keys=True, separators=(",", ":")).encode()
        manifest["capture_id"] = hashlib.sha256(identity).hexdigest()
        (run / "camera/capture_manifest.json").write_text(json.dumps(manifest))
        window_path = run / "window_result.json"
        window = json.loads(window_path.read_text())
        window["camera"].update(capture_manifest="capture_manifest.json", capture_id=manifest["capture_id"])
        window_path.write_text(json.dumps(window))
        ReadReplayFieldsTest.publish_display_contract(run)

    @staticmethod
    def publish_display_contract(run, stimulus_name="replay_stimulus.ndjson", *, schema=2):
        def entry(path):
            data = path.read_bytes()
            return {"path": path.name, "size_bytes": len(data),
                    "sha256": hashlib.sha256(data).hexdigest()}
        window_path = run / "window_result.json"
        window = json.loads(window_path.read_text())
        contract = {"schema_version": 1, "kind": "bench_replay_display_contract",
                    "expected_display_rubric": entry(run / stimulus_name)}
        if "capture_manifest" in window["camera"]:
            manifest = run / "camera" / window["camera"]["capture_manifest"]
            build = run / "build_upload_artifacts.json"
            build.write_text(json.dumps({"expected_runtime_image_id": "b" * 9}))
            window["artifacts"]["build_upload"] = entry(build)
            window["git_sha"] = "a" * 40
            window["runtime_identity"] = {"boot_id": 3, "git_sha": "a" * 7, "image_id": "b" * 9}
            runtime = {**window["runtime_identity"], "build_upload_manifest_sha256": entry(build)["sha256"]}
            if schema == 2:
                runtime["source_git_sha"] = window["git_sha"]
            contract.update(schema_version=schema, runtime=runtime, camera={
                "capture_id": window["camera"]["capture_id"],
                "manifest": {**entry(manifest), "path": f"camera/{manifest.name}"}})
        path = run / "replay_display_contract.json"
        path.write_text(json.dumps(contract))
        window["artifacts"]["replay_display_contract"] = entry(path)
        window_path.write_text(json.dumps(window))

    def test_replay_contract_and_stimulus_changes_cannot_receive_a_visual_pass(self):
        for name in ("replay_display_contract.json", "replay_stimulus.ndjson"):
            for missing in (False, True):
                with self.subTest(name=name, missing=missing), tempfile.TemporaryDirectory() as temporary:
                    image, registration = self.camera_pose(self.radar_frame())
                    run = self.make_run(Path(temporary), registration, declared=True)
                    path = run / name
                    if missing:
                        path.unlink()
                    elif name.endswith(".ndjson"):
                        path.write_bytes(path.read_bytes().replace(b"24150", b"24151"))
                    else:
                        path.write_bytes(path.read_bytes().replace(b'"schema_version": 2', b'"schema_version": 9'))
                    with (mock.patch.object(reader, "frame_at", return_value=(1.18, image)) as decode,
                          self.assertRaisesRegex(ValueError, "replay artifact changed|disappeared")):
                        reader.compare_run(run)
                    decode.assert_not_called()

    def test_replay_reader_uses_verified_stimulus_path_and_rejects_missing_contract(self):
        with tempfile.TemporaryDirectory() as temporary:
            image, registration = self.camera_pose(self.radar_frame())
            run = self.make_run(Path(temporary), registration, declared=True)
            original = run / "replay_stimulus.ndjson"
            original.rename(run / "retained_stimulus.ndjson")
            original.write_bytes(b"unverified stale default")
            self.publish_display_contract(run, "retained_stimulus.ndjson")
            with mock.patch.object(reader, "frame_at", return_value=(1.18, image)):
                report = reader.compare_run(run)
            self.assertEqual("PASS", report["result"])
            window_path = run / "window_result.json"
            window = json.loads(window_path.read_text())
            del window["artifacts"]["replay_display_contract"]
            window_path.write_text(json.dumps(window))
            with (mock.patch.object(reader, "frame_at", return_value=(1.18, image)) as decode,
                  self.assertRaisesRegex(ValueError, "replay artifact ownership")):
                reader.compare_run(run)
            decode.assert_not_called()

    def compare_frame(self, image, registration):
        with tempfile.TemporaryDirectory() as temporary:
            run = self.make_run(Path(temporary), registration)
            with mock.patch.object(reader, "frame_at", return_value=(1.18, image)):
                return reader.compare_run(run)

    def test_manifest_integrity_preserves_valid_and_wrong_visible_fields(self):
        for wrong_band in (False, True):
            with self.subTest(wrong_band=wrong_band), tempfile.TemporaryDirectory() as temporary:
                image, registration = self.camera_pose(self.radar_frame())
                if wrong_band:
                    image = image.copy()
                    image[335:375, 335:390] = 0
                    image[405:445, 335:390] = (240, 240, 240)
                run = self.make_run(Path(temporary), registration, declared=True)
                with mock.patch.object(reader, "frame_at", return_value=(1.18, image)):
                    report = reader.compare_run(run)
                self.assertEqual("FAIL" if wrong_band else "PASS", report["result"])
                self.assertEqual("verified", report["source"]["cameraIntegrity"])
                self.assertEqual("verified", report["source"]["runtimeIntegrity"])
                self.assertEqual("a" * 40, report["source"]["gitSha"])
                self.assertEqual("b" * 9, report["source"]["imageId"])
                self.assertEqual(3, report["source"]["bootId"])
        image, registration = self.camera_pose(self.radar_frame())
        report = self.compare_frame(image, registration)
        self.assertEqual("PASS", report["result"])
        self.assertEqual("legacy-unverified", report["source"]["cameraIntegrity"])
        self.assertEqual("legacy-unverified", report["source"]["runtimeIntegrity"])
        self.assertIsNone(report["source"]["gitSha"])

    def test_legacy_bound_contract_preserves_verified_firmware_abbreviation(self):
        with tempfile.TemporaryDirectory() as temporary:
            image, registration = self.camera_pose(self.radar_frame())
            run = self.make_run(Path(temporary), registration, declared=True)
            self.publish_display_contract(run, schema=1)
            with mock.patch.object(reader, "frame_at", return_value=(1.18, image)):
                report = reader.compare_run(run)
            self.assertEqual("PASS", report["result"])
            self.assertEqual("a" * 7, report["source"]["gitSha"])
            self.assertEqual("verified", report["source"]["runtimeIntegrity"])

    def test_current_display_contract_producer_matches_visual_reader(self):
        from test_bench_window import run_window_module as producer

        with tempfile.TemporaryDirectory() as temporary:
            image, registration = self.camera_pose(self.radar_frame())
            run = self.make_run(Path(temporary), registration, declared=True)
            window_path = run / "window_result.json"
            window = json.loads(window_path.read_text())
            artifacts = window["artifacts"]
            rubric_path = run / "replay_stimulus.ndjson"
            events = [json.loads(line) for line in rubric_path.read_text().splitlines()]
            rubric_path.write_text("".join(json.dumps({**event, "schemaVersion": 4,
                "state": "stimulus_requested", "notifications": []}) + "\n" for event in events))
            artifacts["replay_stimulus"] = {**producer.file_artifact(rubric_path), "event_count": len(events)}
            for name in ("presentation_snapshot", "replay_delivery", "replay_scenario",
                         "v1_emulator_state", "bench_timeline"):
                path = run / f"{name}.json"
                path.write_text(json.dumps({"runtime_selection": {"presentation_policy_slot": 0},
                    "configuration": {"auto_push": {"slots": [
                        {"slot": 0, "alert_persistence_seconds": 0}]}}})
                    if name == "presentation_snapshot" else '{"schemaVersion": 2, "samples": []}')
                artifacts[name] = producer.file_artifact(path)
            (run / "replay_display_contract.json").unlink()
            artifacts["replay_display_contract"] = producer.publish_replay_display_contract(
                run, artifacts=artifacts, runtime_identity=window["runtime_identity"],
                source_commit=window["git_sha"], camera_result=window["camera"])
            window_path.write_text(json.dumps(window))
            with mock.patch.object(reader, "frame_at", return_value=(1.18, image)):
                report = reader.compare_run(run)
            self.assertEqual("PASS", report["result"])
            self.assertEqual(window["git_sha"], report["source"]["gitSha"])
            self.assertEqual(window["camera"]["capture_id"], report["source"]["cameraCaptureId"])

    def test_window_cannot_reassign_bound_firmware_or_camera(self):
        faults = {
            "boot": lambda w: w["runtime_identity"].update(boot_id=4),
            "image": lambda w: w["runtime_identity"].update(image_id="c" * 9),
            "full_commit_same_prefix": lambda w: w.update(git_sha="a" * 7 + "c" * 33),
            "both_git_fields": lambda w: (w.update(git_sha="c" * 40),
                                          w["runtime_identity"].update(git_sha="c" * 7)),
            "build_receipt": lambda w: w["artifacts"].pop("build_upload"),
            "missing_camera": lambda w: w["camera"].pop("capture_manifest"),
        }
        for fault, change in faults.items():
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as temporary:
                image, registration = self.camera_pose(self.radar_frame())
                run = self.make_run(Path(temporary), registration, declared=True)
                window_path = run / "window_result.json"
                window = json.loads(window_path.read_text())
                change(window)
                window_path.write_text(json.dumps(window))
                with (mock.patch.object(reader, "frame_at", return_value=(1.18, image)) as decode,
                      self.assertRaisesRegex((ValueError, RuntimeError), "display contract")):
                    reader.compare_run(run)
                decode.assert_not_called()

    def test_declared_capture_rejects_corrupt_or_missing_files_before_decoding(self):
        for artifact in ("frame_timing", "video", "preflight", "bright_still"):
            for missing in (False, True):
                with self.subTest(artifact=artifact, missing=missing), tempfile.TemporaryDirectory() as temporary:
                    image, registration = self.camera_pose(self.radar_frame())
                    run = self.make_run(Path(temporary), registration, declared=True)
                    manifest = json.loads((run / "camera/capture_manifest.json").read_text())
                    path = run / "camera" / manifest["identity"]["artifacts"][artifact]["path"]
                    if missing:
                        path.unlink()
                    else:
                        original = path.read_bytes()
                        if artifact == "frame_timing":
                            changed = original.replace(b"1180000000", b"1180000001")
                        else:
                            changed = bytes([original[0] ^ 1]) + original[1:]
                        self.assertNotEqual(original, changed)
                        self.assertEqual(len(original), len(changed))
                        path.write_bytes(changed)
                    with (mock.patch.object(reader, "frame_at", return_value=(1.18, image)) as decode,
                          self.assertRaisesRegex(RuntimeError, "changed|disappeared")):
                        reader.compare_run(run)
                    decode.assert_not_called()

    def test_declared_manifest_cannot_silently_become_legacy(self):
        for declaration in (None, "", False, [], "../capture_manifest.json", "missing.json"):
            with self.subTest(declaration=declaration), tempfile.TemporaryDirectory() as temporary:
                image, registration = self.camera_pose(self.radar_frame())
                run = self.make_run(Path(temporary), registration, declared=True)
                path = run / "window_result.json"
                window = json.loads(path.read_text())
                window["camera"]["capture_manifest"] = declaration
                path.write_text(json.dumps(window))
                with (mock.patch.object(reader, "frame_at", return_value=(1.18, image)) as decode,
                      self.assertRaisesRegex(RuntimeError, "manifest|artifact")):
                    reader.compare_run(run)
                decode.assert_not_called()

    def test_manifest_identity_schema_and_replay_suite_are_required(self):
        for change in ("window-id", "identity-digest", "schema", "suite", "suite-shape", "manifest-summary"):
            with self.subTest(change=change), tempfile.TemporaryDirectory() as temporary:
                image, registration = self.camera_pose(self.radar_frame())
                run = self.make_run(Path(temporary), registration, declared=True)
                manifest_path = run / "camera/capture_manifest.json"
                manifest = json.loads(manifest_path.read_text())
                if change == "window-id":
                    window_path = run / "window_result.json"
                    window = json.loads(window_path.read_text())
                    window["camera"]["capture_id"] = "mismatched"
                    window_path.write_text(json.dumps(window))
                elif change in {"suite", "suite-shape"}:
                    manifest["identity"]["suite"] = "display" if change == "suite" else []
                    self.publish_manifest(run, manifest)
                elif change == "manifest-summary":
                    manifest["timestamp_utc"] = "altered fixture timestamp"
                    manifest_path.write_text(json.dumps(manifest))
                else:
                    manifest["schema_version" if change == "schema" else "capture_id"] = "invalid"
                    manifest_path.write_text(json.dumps(manifest))
                with (mock.patch.object(reader, "frame_at", return_value=(1.18, image)) as decode,
                      self.assertRaisesRegex((ValueError, RuntimeError), "schema|identity|suite|artifact changed")):
                    reader.compare_run(run)
                decode.assert_not_called()

    def test_reader_consumes_verified_manifest_paths_instead_of_default_paths(self):
        with tempfile.TemporaryDirectory() as temporary:
            image, registration = self.camera_pose(self.radar_frame())
            run = self.make_run(Path(temporary), registration, declared=True)
            camera = run / "camera"
            manifest = json.loads((camera / "capture_manifest.json").read_text())
            for artifact in ("video", "frame_timing", "preflight"):
                entry = manifest["identity"]["artifacts"][artifact]
                original = camera / entry["path"]
                entry["path"] = "verified_" + entry["path"]
                original.rename(camera / entry["path"])
                original.write_bytes(b"unverified stale default file")
            self.publish_manifest(run, manifest)
            with mock.patch.object(reader, "frame_at", return_value=(1.18, image)) as decode:
                report = reader.compare_run(run)
            self.assertEqual("PASS", report["result"])
            self.assertEqual("verified", report["source"]["cameraIntegrity"])
            self.assertEqual(camera / manifest["identity"]["artifacts"]["video"]["path"], decode.call_args.args[0])

    def test_integrity_errors_are_inconclusive_in_script_and_package_commands(self):
        scripts = Path(reader.__file__).resolve().parents[1]
        env = {**os.environ, "PYTHONPATH": str(scripts), "PYTHONDONTWRITEBYTECODE": "1"}
        for command in ([sys.executable, str(Path(reader.__file__))],
                        [sys.executable, "-m", "bench.read_replay_fields"]):
            for fault in ("missing", "identity", "suite-shape", "corrupt", "stimulus", "contract"):
                with self.subTest(command=command[1:], fault=fault), tempfile.TemporaryDirectory() as temporary:
                    _image, registration = self.camera_pose(self.radar_frame())
                    run = self.make_run(Path(temporary), registration, declared=True)
                    manifest_path = run / "camera/capture_manifest.json"
                    if fault == "missing":
                        manifest_path.unlink()
                    elif fault in {"identity", "suite-shape"}:
                        manifest = json.loads(manifest_path.read_text())
                        if fault == "identity":
                            manifest["capture_id"] = "invalid"
                        else:
                            manifest["identity"]["suite"] = []
                        manifest_path.write_text(json.dumps(manifest))
                    elif fault in {"stimulus", "contract"}:
                        path = run / ("replay_stimulus.ndjson" if fault == "stimulus" else "replay_display_contract.json")
                        path.write_bytes(path.read_bytes() + b" ")
                    else:
                        path = run / "camera/frame_timing.ndjson"
                        path.write_bytes(path.read_bytes().replace(b"1180000000", b"1180000001"))
                    binary = run / "bin"
                    binary.mkdir()
                    ffmpeg = binary / "ffmpeg"
                    ffmpeg.write_text("#!/bin/sh\nexit 93\n")
                    ffmpeg.chmod(0o755)
                    command_env = {**env, "PATH": str(binary) + os.pathsep + env.get("PATH", "")}
                    output = run / "reading.json"
                    result = subprocess.run([*command, str(run), "--output", str(output)],
                                            cwd=temporary, env=command_env, capture_output=True, text=True)
                    self.assertEqual(2, result.returncode, result.stderr)
                    report = json.loads(output.read_text())
                    self.assertEqual("INCONCLUSIVE", report["result"])
                    self.assertRegex(report["reason"], "(camera|replay).*(artifact|identity|suite)")
                    self.assertNotIn("Traceback", result.stderr)

    def test_comparison_reads_registered_translation_and_scale(self):
        image = self.radar_frame()
        for scale, dx, dy in ((1., 0, 0), (1., 0, 60), (1., -80, -60), (.8, 80, 80)):
            with self.subTest(scale=scale, dx=dx, dy=dy):
                moved, registration = self.camera_pose(image, scale, dx, dy)
                report = self.compare_frame(moved, registration)
                self.assertEqual("PASS", report["result"], report)
                self.assertEqual(1, report["secondaryCardTextDirection"]["matched"])

    def test_registered_comparison_still_detects_wrong_visible_band(self):
        image = self.radar_frame()
        image[335:375, 335:390] = 0
        image[405:445, 335:390] = (240, 240, 240)  # X instead of the requested K.
        moved, registration = self.camera_pose(image, dy=60)
        report = self.compare_frame(moved, registration)
        self.assertEqual("FAIL", report["result"])
        self.assertIn({"sequence": 2, "videoSeconds": 1.18, "field": "band",
                       "expected": "k", "observed": "x", "category": "mismatched"},
                      report["exceptions"])

    def test_comparison_rejects_readable_and_gray_extra_cards(self):
        original = self.radar_frame()
        for gray in (False, True):
            with self.subTest(gray=gray):
                image = original.copy()
                if gray:
                    # Below the glyph reader's white threshold, but visibly
                    # occupies the required empty second card region.
                    image[385:409, 731:790] = (85, 85, 85)
                else:
                    image[378:455, 659:884] = original[378:455, 410:635]
                moved, registration = self.camera_pose(image)
                report = self.compare_frame(moved, registration)
                self.assertEqual("FAIL", report["result"], report)
                self.assertEqual(1, report["secondaryCardTextDirection"]["matched"])
                self.assertEqual(1, report["secondaryCardCompleteness"]["mismatched"])
                self.assertTrue(any(row.get("occupiedCount") == 2 for row in report["exceptions"]))
        moved, registration = self.camera_pose(original)
        self.assertEqual("PASS", self.compare_frame(moved, registration)["result"])

    def test_comparison_requires_empty_cards_when_none_are_expected(self):
        for extra in (False, True):
            with self.subTest(extra=extra), tempfile.TemporaryDirectory() as temporary:
                image = self.radar_frame()
                if not extra:
                    image[378:455, 410:635] = 0
                moved, registration = self.camera_pose(image)
                run = self.make_run(Path(temporary), registration)
                path = run / "replay_stimulus.ndjson"
                rows = [json.loads(line) for line in path.read_text().splitlines()]
                for row in rows:
                    row["expected"]["alerts"] = [row["expected"]["alerts"][0]]
                path.write_text("".join(json.dumps(row) + "\n" for row in rows))
                self.publish_display_contract(run)
                with mock.patch.object(reader, "frame_at", return_value=(1.18, moved)):
                    report = reader.compare_run(run)
                self.assertEqual("FAIL" if extra else "PASS", report["result"], report)
                self.assertEqual(1, report["secondaryCardCompleteness"]["mismatched" if extra else "matched"])

    def test_matching_occupied_count_does_not_bless_unreadable_card_identity(self):
        image = self.radar_frame()
        image[378:455, 410:635] = 0
        image[385:409, 482:542] = (85, 85, 85)
        moved, registration = self.camera_pose(image)
        report = self.compare_frame(moved, registration)
        self.assertEqual("INCONCLUSIVE", report["result"], report)
        self.assertEqual(1, report["secondaryCardCompleteness"]["unreadable"])

    def test_live_ku_card_is_expected_and_unsupported_secondary_is_inconclusive(self):
        for band in ("ku", "laser"):
            with self.subTest(band=band), tempfile.TemporaryDirectory() as temporary:
                image = self.radar_frame()
                if band == "ku":
                    for index, character in enumerate("13.450"):
                        x = 737 + 19 * index
                        image[385:409, x:x + 16][CARD_TEMPLATES[character]] = (240, 240, 240)
                    image[393:401, 673:693] = (240, 240, 240)
                else:
                    image[385:409, 731:790] = (85, 85, 85)
                moved, registration = self.camera_pose(image)
                run = self.make_run(Path(temporary), registration)
                path = run / "replay_stimulus.ndjson"
                rows = [json.loads(line) for line in path.read_text().splitlines()]
                for row in rows:
                    row["expected"]["alerts"].append({"priority": False, "band": band,
                        "frequencyMHz": 13450 if band == "ku" else 0, "direction": "SIDE"})
                path.write_text("".join(json.dumps(row) + "\n" for row in rows))
                self.publish_display_contract(run)
                with mock.patch.object(reader, "frame_at", return_value=(1.18, moved)):
                    report = reader.compare_run(run)
                self.assertEqual("PASS" if band == "ku" else "INCONCLUSIVE", report["result"], report)
                self.assertEqual(1, report["secondaryCardCompleteness"]["matched" if band == "ku" else "unreadable"])

    def test_retained_card_grace_ends_before_exact_count_is_required(self):
        for evidence in ("bound", "bound_clean", "duplicates", "duplicates_clean", "legacy", "changed",
                         "display_only", "wrong_row_count", "reversed_clock"):
            with self.subTest(evidence=evidence), tempfile.TemporaryDirectory() as temporary:
                image = self.radar_frame()
                if evidence.startswith("duplicates"):
                    image[378:455, 410:635] = 0
                    for index, character in enumerate("24.150"):
                        x = 488 + 19 * index
                        image[385:409, x:x + 16][CARD_TEMPLATES[character]] = (240, 240, 240)
                    image[393:401, 424:444] = (240, 240, 240)
                    image[235:259, 282:290] = 0
                    image[235:259, 250:258] = (240, 100, 40)  # Count2.
                clean = image.copy()
                image[385:409, 731:790] = (85, 85, 85)  # Previous alert's gray card.
                moved, registration = self.camera_pose(image)
                run = self.make_run(Path(temporary), registration)
                path = run / "replay_stimulus.ndjson"
                base = json.loads(path.read_text().splitlines()[0])
                if evidence.startswith("duplicates"):
                    base["expected"]["alerts"][1].update(frequencyMHz=24150, photoType=0)
                    base["expected"]["bogeyCounterChar"] = "2"
                rows = []
                for sequence, when in enumerate((1., 1.333, 1.666, 6., 6.333), 1):
                    row = json.loads(json.dumps(base))
                    row.update(stimulusSequence=sequence, requestedHostMonotonicNs=round(when * 1e9))
                    if sequence == 1:
                        row["expected"]["alerts"].append({"priority": False,
                            "band": "k" if evidence.startswith("duplicates") else "ka",
                            "frequencyMHz": 24150 if evidence.startswith("duplicates") else 35500,
                            "direction": "REAR"})
                        if evidence.startswith("duplicates"):
                            row["expected"]["bogeyCounterChar"] = "3"
                    if sequence == 2:
                        packets = ("AAD8EA4308125E569F00440060AB", "AAD8EA430822878CA800228036AB",
                                   "AAD8EA31095B5B1F22000C0C40F5AB")
                        if evidence == "display_only":
                            packets = (packets[-1],) * 3
                        elif evidence == "wrong_row_count":
                            wrong = bytearray.fromhex(packets[0]); wrong[5] = 0x13
                            wrong[-2] = sum(wrong[:-2]) % 256
                            packets = (wrong.hex().upper(), *packets[1:])
                        row["notifications"] = [{"ordinal": ordinal, "bytesHex": packet,
                            "channel": "display_short", "kind": "alert_row" if ordinal < 2 else "display_frame",
                            **({"alertRowCount": 2, "alertRowIndex": ordinal+1} if ordinal < 2 else {})}
                            for ordinal, packet in enumerate(packets)]
                    rows.append(row)
                path.write_text("".join(json.dumps(row) + "\n" for row in rows))
                (run / "camera/frame_timing.ndjson").write_text("".join(json.dumps({
                    "status": "written", "host_capture_ns": row["requestedHostMonotonicNs"] + 180_000_000,
                    "video_pts_value": row["requestedHostMonotonicNs"] + 180_000_000,
                    "video_pts_timescale": 1_000_000_000}) + "\n" for row in rows))
                self.publish_display_contract(run)
                contract_path = run / "replay_display_contract.json"
                contract = json.loads(contract_path.read_text())
                if evidence != "legacy":
                    snapshot = run / "presentation_snapshot.json"
                    snapshot.write_text(json.dumps({"runtime_selection": {"presentation_policy_slot": 0},
                        "configuration": {"auto_push": {"slots": [
                            {"slot": 0, "alert_persistence_seconds": 4}]}}}))
                    delivery = run / "replay_delivery.ndjson"
                    delivery.write_text("".join(json.dumps({"state": "notification_accepted",
                        "stimulusSequence": 2, "emissionOrdinal": ordinal, "characteristic": "B2CE",
                        "hostMonotonicNs": 1_334_000_000 + (-ordinal if evidence == "reversed_clock" else ordinal),
                        "payloadHex": packet, "payloadSha256": hashlib.sha256(bytes.fromhex(packet)).hexdigest()
                    }) + "\n" for ordinal, packet in enumerate(packets)))
                    for key, artifact in (("presentation_snapshot", snapshot), ("notification_delivery", delivery)):
                        data = artifact.read_bytes()
                        contract[key] = {"path": artifact.name, "size_bytes": len(data),
                                         "sha256": hashlib.sha256(data).hexdigest()}
                    if evidence == "changed":
                        snapshot.write_bytes(snapshot.read_bytes().replace(b'"seconds": 4', b'"seconds": 0') + b" ")
                contract_path.write_text(json.dumps(contract))
                window_path = run / "window_result.json"
                window = json.loads(window_path.read_text())
                data = contract_path.read_bytes()
                window["artifacts"]["replay_display_contract"].update(
                    size_bytes=len(data), sha256=hashlib.sha256(data).hexdigest())
                window_path.write_text(json.dumps(window))
                clean, _ = self.camera_pose(clean)
                with mock.patch.object(reader, "frame_at", side_effect=lambda video, when:
                                       (when, clean if evidence.endswith("_clean") and when > 5 else moved)):
                    if evidence == "changed":
                        with self.assertRaisesRegex(ValueError, "replay artifact changed"):
                            reader.compare_run(run)
                    elif evidence in ("display_only", "wrong_row_count", "reversed_clock"):
                        with self.assertRaisesRegex(ValueError, "accepted removal bundle"):
                            reader.compare_run(run)
                    else:
                        report = reader.compare_run(run)
                        if evidence in ("bound", "bound_clean", "duplicates", "duplicates_clean"):
                            self.assertEqual("PASS" if evidence.endswith("_clean") else "FAIL", report["result"], report)
                            self.assertEqual(1, report["secondaryCardCompleteness"]["deferredWithinPersistence"])
                            self.assertEqual(1, report["secondaryCardCompleteness"][
                                "matched" if evidence.endswith("_clean") else "mismatched"])
                            if not evidence.endswith("_clean"):
                                self.assertTrue(any(row.get("sequence") == 4 and row.get("field") ==
                                                    "secondaryCardCompleteness" for row in report["exceptions"]))
                        else:
                            self.assertEqual("INCONCLUSIVE", report["result"], report)
                            self.assertEqual(2, report["secondaryCardCompleteness"]["unreadable"])

    def test_returning_duplicate_cannot_discard_an_unknown_retention_bound(self):
        alert = {"band": "k", "frequencyMHz": 24150, "priority": False}
        stimuli = [{"stimulusSequence": sequence, "requestedHostMonotonicNs": sequence * 1_000_000_000,
                    "expected": {"alerts": [dict(alert) for _ in range(count)]}}
                   for sequence, count in enumerate((3, 2, 1, 2), 1)]
        packets = ("AAD8EA4308115E569F004480DFAB", "AAD8EA310906060F44440C0C40A1AB")
        stimuli[2]["notifications"] = [{"ordinal": ordinal, "bytesHex": packet,
            "channel": "display_short", "kind": "alert_row" if ordinal == 0 else "display_frame",
            **({"alertRowCount": 1, "alertRowIndex": 1} if ordinal == 0 else {})}
            for ordinal, packet in enumerate(packets)]
        snapshot = {"runtime_selection": {"presentation_policy_slot": 0},
                    "configuration": {"auto_push": {"slots": [{"slot": 0, "alert_persistence_seconds": 4}]}}}
        delivery = [{"state": "notification_accepted", "stimulusSequence": 3,
                     "emissionOrdinal": ordinal, "characteristic": "B2CE", "hostMonotonicNs": 3_001_000_000+ordinal,
                     "payloadHex": packet, "payloadSha256": hashlib.sha256(bytes.fromhex(packet)).hexdigest()}
                    for ordinal, packet in enumerate(packets)]
        contract = {key: {"sha256": "fixture"} for key in ("presentation_snapshot", "notification_delivery")}
        with mock.patch.object(reader, "verified_replay_artifact", side_effect=(
                json.dumps(snapshot).encode(), "\n".join(json.dumps(row) for row in delivery).encode())):
            context, _metadata = reader.card_retention_context(Path("unused"), contract, stimuli)
        self.assertIsNone(context[2][0])
        self.assertEqual(2, len(context[3]))
        self.assertEqual([None], context[4])

    def test_comparison_requires_usable_registration_transform(self):
        image = self.radar_frame()
        for crop in (None, [0, 0, 0, .5], [0, 0, 2, .5], [0, 0, float("nan"), .5]):
            with self.subTest(crop=crop), self.assertRaisesRegex(ValueError, "transform|crop"):
                self.compare_frame(image, {"result": "PASS", "transform": {
                    "kind": "dynamic_similarity", "crop_fractions": crop}})

    def test_photo_subtype_is_read_from_pixels_without_expected_input(self):
        image = np.zeros((720, 1280, 3), dtype=np.uint8)
        for index, character in enumerate("MRCT"):
            x = 460 + 19 * index
            image[385:409, x:x + 16][CARD_TEMPLATES[character]] = (200, 40, 170)
        image[393:401, 424:444] = (240, 240, 240)  # Card's SIDE arrow.

        self.assertEqual((True, "MRCT", "SIDE"), read_pixels(image)["cards"][0])

    def test_photo_expectation_uses_subtype_not_frequency(self):
        stimulus = {"expected": {"alerts": [
            {"band": "k", "frequencyMHz": 24125, "photoType": 1,
             "direction": "REAR", "priority": False}]}}
        self.assertEqual([("MRCT", "REAR")], secondary_identities(stimulus))

    def test_numeric_photo_card_cannot_match_subtype(self):
        image = np.zeros((720, 1280, 3), dtype=np.uint8)
        for index, character in enumerate("24.125"):
            x = 488 + 19 * index
            image[385:409, x:x + 16][CARD_TEMPLATES[character]] = (240, 240, 240)
        image[393:401, 424:444] = (240, 240, 240)

        observed = read_pixels(image)["cards"][0]
        self.assertEqual((True, "24.125", "SIDE"), observed)
        self.assertNotEqual(("MRCT", "SIDE"), observed[1:])

    def test_numeric_card_recovers_vertical_camera_shift(self):
        image = np.zeros((720, 1280, 3), dtype=np.uint8)
        for index, character in enumerate("24.150"):
            x = 488 + 19 * index
            image[388:412, x:x + 16][CARD_TEMPLATES[character]] = (240, 240, 240)
        image[393:401, 424:444] = (240, 240, 240)

        self.assertEqual((True, "24.150", "SIDE"), read_pixels(image)["cards"][0])

    def test_post_capture_report_has_distinct_exit_statuses(self):
        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary) / "visual_fields_result.json"
            for result, status in (("PASS", 0), ("FAIL", 1), ("INCONCLUSIVE", 2)):
                with (mock.patch.object(sys, "argv", ["reader", "unused", "--output", str(output)]),
                      mock.patch.object(reader.shutil, "which", return_value="ffmpeg"),
                      mock.patch.object(reader, "compare_run", return_value={"result": result})):
                    with self.assertRaises(SystemExit) as exit_result:
                        reader.main()
                self.assertEqual(status, exit_result.exception.code)
                self.assertEqual(result, json.loads(output.read_text())["result"])

    def test_incomplete_raw_capture_cannot_receive_visual_pass(self):
        with tempfile.TemporaryDirectory() as temporary:
            run = Path(temporary)
            (run / "window_result.json").write_text('{"result":"COLLECTION_FAILED"}')
            with self.assertRaisesRegex(ValueError, "not complete and qualified"):
                reader.compare_run(run)


if __name__ == "__main__":
    unittest.main()
