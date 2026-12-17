#!/usr/bin/env python3
"""Focused regressions for fixed-profile camera admission and smoke."""

from __future__ import annotations

import hashlib
import contextlib
import io
import json
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from types import SimpleNamespace
from typing import Any
from unittest.mock import call, patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts" / "bench"))

import camera_preflight as preflight_module  # noqa: E402
import run_window as run_window_module  # noqa: E402
from camera_artifacts import build_capture_manifest  # noqa: E402
from camera_capture import VIDEO_EXPOSURE, CameraCapture  # noqa: E402
from camera_registration import (  # noqa: E402
    DISPLAY_CROP_HEIGHT,
    DISPLAY_CROP_WIDTH,
    DISPLAY_CROP_X,
    DISPLAY_CROP_Y,
    REFERENCE_ANCHOR_X,
    REFERENCE_ANCHOR_Y,
    REGISTRATION_HEIGHT,
    REGISTRATION_WIDTH,
    CameraRegistrationError,
    detect_display_crop_registration,
)
from camera_preflight import run_camera_preflight, run_camera_smoke  # noqa: E402
from run_window import CameraPreflightFailure, collect_live  # noqa: E402


def assert_true(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


SCAN_GLYPHS = (
    ("11111", "10000", "10000", "11111", "00001", "00001", "11111"),
    ("11111", "10000", "10000", "10000", "10000", "10000", "11111"),
    ("01110", "10001", "10001", "11111", "10001", "10001", "10001"),
    ("10001", "11001", "10101", "10011", "10001", "10001", "10001"),
)
GLYPH_CELL_WIDTH = 5
GLYPH_CELL_HEIGHT = 7
GLYPH_GAP_CELLS = 2
LANDMARK_WIDTH = (4 * 5 + 3 * GLYPH_GAP_CELLS) * GLYPH_CELL_WIDTH
LANDMARK_HEIGHT = 7 * GLYPH_CELL_HEIGHT


def landmark_origin(offset_x: float, offset_y: float, width: int, height: int) -> tuple[int, int]:
    anchor_x = REGISTRATION_WIDTH * (
        DISPLAY_CROP_X + DISPLAY_CROP_WIDTH * (REFERENCE_ANCHOR_X + offset_x) / 480
    )
    anchor_y = REGISTRATION_HEIGHT * (
        DISPLAY_CROP_Y + DISPLAY_CROP_HEIGHT * (REFERENCE_ANCHOR_Y + offset_y) / 200
    )
    return round(anchor_x - (width - 1) / 2), round(anchor_y - (height - 1) / 2)


def registration_fixture(
    offset_x: float,
    offset_y: float,
    *,
    cell_width: int = GLYPH_CELL_WIDTH,
    cell_height: int = GLYPH_CELL_HEIGHT,
) -> bytes:
    frame = bytearray(REGISTRATION_WIDTH * REGISTRATION_HEIGHT * 3)
    landmark_width = (4 * 5 + 3 * GLYPH_GAP_CELLS) * cell_width
    landmark_height = 7 * cell_height
    x0, y0 = landmark_origin(offset_x, offset_y, landmark_width, landmark_height)
    cursor_cells = 0
    for glyph in SCAN_GLYPHS:
        for cell_y, row in enumerate(glyph):
            for cell_x, active in enumerate(row):
                if active != "1":
                    continue
                pixel_x0 = x0 + (cursor_cells + cell_x) * cell_width
                pixel_y0 = y0 + cell_y * cell_height
                for y in range(pixel_y0, pixel_y0 + cell_height):
                    for x in range(pixel_x0, pixel_x0 + cell_width):
                        index = (y * REGISTRATION_WIDTH + x) * 3
                        frame[index : index + 3] = bytes((255, 100, 10))
        cursor_cells += 5 + GLYPH_GAP_CELLS
    return bytes(frame)


def rectangle_fixture(
    offset_x: float,
    offset_y: float,
    *,
    width: int = LANDMARK_WIDTH,
    height: int = LANDMARK_HEIGHT,
    outline: bool = False,
) -> bytes:
    frame = bytearray(REGISTRATION_WIDTH * REGISTRATION_HEIGHT * 3)
    x0, y0 = landmark_origin(offset_x, offset_y, width, height)
    for y in range(y0, y0 + height):
        for x in range(x0, x0 + width):
            if outline and x not in {x0, x0 + width - 1} and y not in {y0, y0 + height - 1}:
                continue
            index = (y * REGISTRATION_WIDTH + x) * 3
            frame[index : index + 3] = bytes((255, 100, 10))
    return bytes(frame)


def obscured_fixture(offset_x: float, offset_y: float) -> bytes:
    frame = bytearray(registration_fixture(offset_x, offset_y))
    x0, y0 = landmark_origin(offset_x, offset_y, LANDMARK_WIDTH, LANDMARK_HEIGHT)
    band_y0 = y0 + LANDMARK_HEIGHT // 2 - 5
    for y in range(band_y0, band_y0 + 10):
        for x in range(x0, x0 + LANDMARK_WIDTH):
            index = (y * REGISTRATION_WIDTH + x) * 3
            frame[index : index + 3] = bytes((255, 100, 10))
    return bytes(frame)


def center_black_occluded_fixture(offset_x: float, offset_y: float) -> bytes:
    """Match the verifier reproduction: erase a centered 30px band of the 49px glyph."""
    frame = bytearray(registration_fixture(offset_x, offset_y))
    x0, y0 = landmark_origin(offset_x, offset_y, LANDMARK_WIDTH, LANDMARK_HEIGHT)
    occlusion_height = 30
    occlusion_y0 = y0 + (LANDMARK_HEIGHT - occlusion_height) // 2
    for y in range(occlusion_y0, occlusion_y0 + occlusion_height):
        for x in range(x0, x0 + LANDMARK_WIDTH):
            index = (y * REGISTRATION_WIDTH + x) * 3
            frame[index : index + 3] = bytes((0, 0, 0))
    return bytes(frame)


class FakeCamera:
    def __init__(
        self,
        out_dir: Path,
        expected_duration_s: int,
        *,
        start_ok: bool = True,
        smoke_capture_ok: bool = False,
        profile_updates: dict[str, Any] | None = None,
    ) -> None:
        self.out_dir = out_dir
        self.expected_duration_s = expected_duration_s
        self.camera_name = "Global Shutter Camera"
        self.camera_device_index = 0
        self.ffmpeg = "ffmpeg"
        self.preflight_path = out_dir / "session_start_exp50.jpg"
        self.preflight_result_path = out_dir / "camera_preflight.json"
        self.result_path = out_dir / "camera_result.json"
        self.video_path = out_dir / "evidence_exp50.mov"
        self.frame_timing_path = out_dir / "frame_timing.ndjson"
        self.video_timing_path = out_dir / "video_timing_verification.json"
        self.bright_still_path = out_dir / "final_auto.jpg"
        self.dim_still_path = out_dir / "final_profile.jpg"
        self.recording_started_monotonic = None
        self.errors: list[str] = []
        self.start_ok = start_ok
        self.smoke_capture_ok = smoke_capture_ok
        self.profile_updates = dict(profile_updates or {})
        self.running = False
        self.start_calls = 0
        self.abort_calls = 0
        self.stop_calls = 0
        self.health_checks = 0

    def profile(self) -> dict[str, Any]:
        return {
            "auto_exposure_mode": 8,
            "auto_exposure_priority": 0,
            "focus_abs": 306,
            "video_exposure_time_abs": 50,
            "gain": 128,
            "framerate": 200,
            "input_pixel_format": "nv12",
            "video_size": "1280x720",
            "capture_backend": "avfoundation_native",
            **self.profile_updates,
        }

    def start(self) -> bool:
        self.start_calls += 1
        self.out_dir.mkdir(parents=True, exist_ok=True)
        if not self.start_ok:
            self.errors.append("camera unavailable")
            self._write_result("CAPTURE_FAILED")
            return False
        self.preflight_path.write_bytes(b"fixed session still")
        self.video_path.write_bytes(b"short video")
        self.frame_timing_path.write_text('{"frame":0,"host_monotonic_ns":1}\n', encoding="utf-8")
        self.video_timing_path.write_text('{"status":"verified"}\n', encoding="utf-8")
        self.bright_still_path.write_bytes(b"bright still")
        self.dim_still_path.write_bytes(b"dim still")
        self.running = True
        self._write_result("RECORDING")
        return True

    def _write_result(self, result: str) -> None:
        self.result_path.write_text(
            json.dumps(
                {
                    "schema_version": 2,
                    "kind": "bench_camera_evidence",
                    "result": result,
                    "camera_name": self.camera_name,
                    "camera_device_index": self.camera_device_index,
                    "profile": self.profile(),
                    "expected_duration_seconds": self.expected_duration_s,
                    "video": self.video_path.name if self.video_path.is_file() else "",
                    "video_duration_seconds": 3.5 if result == "CAPTURED" else 0.0,
                    "video_probe": {
                        "duration_seconds": 3.5,
                        "width": 1280,
                        "height": 720,
                        "average_frame_rate": 199.5,
                    }
                    if result == "CAPTURED"
                    else {},
                    "frame_timing": self.frame_timing_path.name if self.frame_timing_path.is_file() else "",
                    "video_timing_verification": (
                        self.video_timing_path.name if self.video_timing_path.is_file() else ""
                    ),
                    "video_timing_verification_result": (
                        {"status": "verified"} if result == "CAPTURED" else {}
                    ),
                    "session_start_still": self.preflight_path.name if self.preflight_path.is_file() else "",
                    "bright_still": self.bright_still_path.name if self.bright_still_path.is_file() else "",
                    "dim_still": self.dim_still_path.name if self.dim_still_path.is_file() else "",
                    "profile_validation": {"result": "PASS"} if result == "CAPTURED" else {},
                    "errors": list(self.errors),
                }
            )
            + "\n",
            encoding="utf-8",
        )

    def abort(self, diagnostic_code: str) -> dict[str, Any]:
        self.abort_calls += 1
        self.running = False
        self.errors.append(diagnostic_code)
        self._write_result("CAPTURE_FAILED")
        return {"result": "CAPTURE_FAILED", "errors": list(self.errors)}

    def stop(self, collection_completed: bool) -> dict[str, Any]:
        self.stop_calls += 1
        self.running = False
        result = "CAPTURED" if self.smoke_capture_ok or collection_completed else "CAPTURE_FAILED"
        self._write_result(result)
        return {"result": result, "errors": list(self.errors)}

    def health_problem(self) -> str:
        self.health_checks += 1
        return ""


def with_calibrator(fake: Any, callback: Any) -> Any:
    original = preflight_module.calibrate_display_crop
    preflight_module.calibrate_display_crop = fake
    try:
        return callback()
    finally:
        preflight_module.calibrate_display_crop = original


def test_video_gain_is_configured_reported_and_validated() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        camera = CameraCapture(Path(tmp) / "camera", 1)
        controls: dict[str, int] = {}
        camera._set_control = lambda name, value: controls.__setitem__(name, value)
        camera._read_controls = lambda names: {
            name: bool(controls[name]) if name in ("auto-focus", "auto-white-balance-temp") else controls[name]
            for name in names
        }
        camera._configure(VIDEO_EXPOSURE)
        assert_true(controls["gain"] == 128, "video gain was not configured to 128")
        assert_true(camera.profile()["gain"] == 128, "reported video gain differs from configuration")
        assert_true(camera._validate_live_profile()["gain"] == 128, "configured gain was not admitted")

        controls["gain"] = 0
        try:
            camera._validate_live_profile()
        except RuntimeError as exc:
            assert_true("gain=0 (expected 128)" in str(exc), f"wrong gain mismatch: {exc}")
        else:
            raise AssertionError("live gain 0 was admitted")

        stale = FakeCamera(Path(tmp) / "stale", 1, profile_updates={"gain": 0})
        result = run_camera_preflight(stale)
        assert_true(result["result"] == "INCONCLUSIVE", "old gain profile passed preflight")
        mismatch = result["diagnostics"][0]["measured"]["mismatched_fields"]["gain"]
        assert_true(mismatch == {"measured": 0, "expected": 128}, f"wrong gain evidence: {result}")
        assert_true(stale.start_calls == 0, "old gain profile opened the camera")


def test_profile_is_written_idle_and_verified_in_the_live_session() -> None:
    import camera_capture

    for fault in ("manual", "priority", "timeout", "reset", "missing", "duplicate", "invalid", "ok"):
        with tempfile.TemporaryDirectory() as tmp:
            camera = CameraCapture(Path(tmp), 1)
            camera.uvc_util = Path("uvc-util")
            camera.swift = "swift"
            events = []
            controls = {}

            def request(args, **kwargs):
                assert_true(kwargs.get("timeout") == 10, "unbounded control operation")
                if args[3] == "-s":
                    assert_true(not camera.recorder_launch_attempted, "settings changed during capture")
                    key, value = args[4].split("=")
                    events.append(args[4])
                    if fault == "timeout":
                        raise subprocess.TimeoutExpired(args, 10)
                    if key == "auto-exposure-mode" and fault == {"1": "manual", "8": "priority"}[value]:
                        return subprocess.CompletedProcess(args, 13, "write failed")
                    controls[key] = "false" if key in ("auto-focus", "auto-white-balance-temp") else value
                    return subprocess.CompletedProcess(args, 0, "")
                assert_true(events[-1] == "settled" and not camera.start_marker_path.exists(),
                            "readback must precede permission to record")
                events.append("readback")
                keys = args[4::2]
                assert_true(len(keys) == len(set(keys)) == 8, "all live controls required")
                if fault == "reset":
                    controls["auto-exposure-mode"] = "1"
                if fault == "invalid":
                    controls["gain"] = "unknown"
                lines = [f"{key} = {controls[key]}" for key in keys]
                if fault == "missing":
                    lines.pop()
                if fault == "duplicate":
                    lines.append(lines[0])
                return subprocess.CompletedProcess(args, 0, "\n".join(lines), "")

            def launch(*args, **kwargs):
                assert_true(events[-1] == "auto-exposure-mode=8", "recorder opened before profile completion")
                events.append("launch")
                return SimpleNamespace(poll=lambda: 0, returncode=0)

            def marker(path, *args):
                if path == camera.session_ready_path:
                    events.append("stream")
                else:
                    assert_true(events[-1] == "readback" and camera.start_marker_path.exists(),
                                "recording began without live verification")
                return {"result": "READY"}

            with (patch.object(camera, "_require_tools"), patch.object(camera_capture, "_camera_command", return_value=[]),
                  patch.object(camera_capture.subprocess, "run", side_effect=request),
                  patch.object(camera_capture.subprocess, "Popen", side_effect=launch),
                  patch.object(camera_capture.time, "sleep", side_effect=lambda t:
                               events.append("settled") if t == camera_capture.CAMERA_PROFILE_SETTLE_S else None),
                  patch.object(camera, "_wait_for_marker", side_effect=marker),
                  patch.object(camera, "_ingest_first_frame_event"), patch.object(camera, "_extract_video_still")):
                started = camera.start()
                if started:
                    camera._stop_process()
            assert_true(started == (fault == "ok") and started == camera.start_marker_path.exists(),
                        f"{fault} admitted incorrect camera evidence: {camera.errors}")
            if fault in ("manual", "priority", "timeout"):
                assignment = {"manual": "auto-exposure-mode=1", "priority": "auto-exposure-mode=8",
                              "timeout": "auto-focus=0"}[fault]
                receipt = json.loads(camera.result_path.read_text())
                assert_true(receipt["recorder_launch_attempted"] is False and events.count(assignment) == 1
                            and events[-1] == assignment and assignment in receipt["errors"][0],
                            f"{fault} did not stop at the first failed control")
            else:
                assert_true(events[-4:] == ["launch", "stream", "settled", "readback"], "wrong admission order")


def test_recorder_failure_takes_precedence_over_delayed_readiness() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        camera = CameraCapture(Path(tmp), 1)
        ready = camera.recording_ready_path
        ready.write_text('{"result":"READY"}', encoding="utf-8")
        assert_true(camera._wait_for_marker(ready, 1, "recording readiness") == {"result": "READY"},
                    "healthy recorder readiness was refused")

        camera.failure_marker_path.write_text(json.dumps({
            "code": "timing_sidecar_buffer_full",
            "message": "camera timing sidecar exceeded its buffered capacity",
        }), encoding="utf-8")
        try:
            camera._wait_for_marker(ready, 1, "recording readiness")
        except RuntimeError as exc:
            assert_true("timing_sidecar_buffer_full" in str(exc), f"wrong readiness refusal: {exc}")
        else:
            raise AssertionError("known recorder failure was admitted as ready")


def test_dynamic_fixture_records_crop_exposure_and_hash() -> None:
    expected_x, expected_y = 24.0, -6.0

    def calibrate(_path: Path, _ffmpeg: str) -> tuple[float, float, dict[str, Any]]:
        return detect_display_crop_registration(registration_fixture(expected_x, expected_y))

    with tempfile.TemporaryDirectory() as tmp:
        camera = FakeCamera(Path(tmp), 300)
        result = with_calibrator(calibrate, lambda: run_camera_preflight(camera))
        assert_true(result["result"] == "PASS", f"bounded preflight failed: {result}")
        transform = result["registration"]["transform"]
        assert_true(transform["kind"] == "dynamic_similarity", f"wrong transform: {transform}")
        assert_true(
            all(0.0 <= value <= 1.0 for value in transform["crop_fractions"]),
            f"dynamic crop escaped the frame: {transform}",
        )
        assert_true(result["camera"]["exposure_time_abs"] == 50, f"wrong exposure: {result}")
        expected_hash = hashlib.sha256(camera.preflight_path.read_bytes()).hexdigest()
        assert_true(result["source_still"]["sha256"] == expected_hash, "source still hash was lost")
        assert_true(camera.start_calls == 1 and camera.running, "passing preflight did not continue once")


def test_reseated_dut_position_and_scale_are_applied_before_capture() -> None:
    expected_x, expected_y = 67.0, 40.0

    _actual_x, _actual_y, registration = detect_display_crop_registration(
        registration_fixture(expected_x, expected_y, cell_width=6, cell_height=8)
    )

    assert_true(registration["result"] == "PASS", f"reseated DUT registration failed: {registration}")
    assert_true(
        registration["transform"]["scale"] > 1.05,
        f"closer DUT scale was not measured: {registration}",
    )
    assert_true(
        registration["transform"]["kind"] == "dynamic_similarity",
        f"dynamic transform was not recorded: {registration}",
    )


def expect_registration_code(frame: bytes, code: str) -> None:
    try:
        detect_display_crop_registration(frame)
    except CameraRegistrationError as exc:
        assert_true(exc.diagnostic["code"] == code, f"wrong diagnostic: {exc.diagnostic}")
        assert_true(
            "measured" in exc.diagnostic and "thresholds" in exc.diagnostic,
            "diagnostic lacks bounds",
        )
    else:
        raise AssertionError(f"registration unexpectedly passed instead of {code}")


def test_registration_refusal_codes_are_precise() -> None:
    expect_registration_code(
        registration_fixture(350.0, 0.0),
        "screen_crop_outside_frame",
    )
    expect_registration_code(
        registration_fixture(0.0, 220.0),
        "screen_crop_outside_frame",
    )
    expect_registration_code(
        bytes(REGISTRATION_WIDTH * REGISTRATION_HEIGHT * 3),
        "screen_landmark_not_found",
    )
    expect_registration_code(
        rectangle_fixture(0.0, 0.0, width=20, height=10),
        "screen_landmark_geometry_invalid",
    )
    for unreadable in (
        rectangle_fixture(0.0, 0.0),
        rectangle_fixture(0.0, 0.0, outline=True),
        obscured_fixture(0.0, 0.0),
    ):
        expect_registration_code(unreadable, "screen_landmark_unreadable")

    try:
        detect_display_crop_registration(center_black_occluded_fixture(0.0, 0.0))
    except CameraRegistrationError as exc:
        assert_true(exc.diagnostic["code"] == "screen_landmark_unreadable", f"{exc.diagnostic}")
        assert_true(
            exc.diagnostic["measured"]["maximum_blank_row_run_pixels"] == 30,
            f"centered occlusion topology was not measured exactly: {exc.diagnostic}",
        )
        assert_true(
            exc.diagnostic["thresholds"]["maximum_blank_row_run_pixels"] == 2,
            f"centered occlusion threshold was not recorded: {exc.diagnostic}",
        )
    else:
        raise AssertionError("centered 30px black occlusion passed SCAN readability")


def test_decode_and_start_failures_stop_cleanly() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        decode_camera = FakeCamera(Path(tmp) / "decode", 300)
        decoded = with_calibrator(
            lambda *_args: (_ for _ in ()).throw(
                RuntimeError(
                    "invalid JPEG /Users/"
                    + "private-owner/workspace /dev/cu."
                    + "private-port AA:BB:CC:DD:EE:FF SSID='private-network'"
                )
            ),
            lambda: run_camera_preflight(decode_camera),
        )
        assert_true(decoded["diagnostics"][0]["code"] == "preflight_decode_failed", f"{decoded}")
        persisted = decode_camera.preflight_result_path.read_text(encoding="utf-8")
        for private_value in (
            "private-owner",
            "cu.private-port",
            "AA:BB:CC:DD:EE:FF",
            "private-network",
        ):
            assert_true(private_value not in persisted, f"private camera error survived: {persisted}")
            assert_true(private_value not in json.dumps(decoded), f"returned camera error survived: {decoded}")
        assert_true(
            decode_camera.abort_calls == 1 and not decode_camera.running,
            "decode refusal leaked recorder",
        )

        start_camera = FakeCamera(Path(tmp) / "start", 300, start_ok=False)
        started = run_camera_preflight(start_camera)
        assert_true(started["diagnostics"][0]["code"] == "capture_start_failed", f"{started}")
        assert_true(not start_camera.running, "failed camera start remained active")


def test_profile_mismatch_refuses_before_camera_start() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        camera = FakeCamera(
            Path(tmp) / "exposure",
            300,
            profile_updates={"video_exposure_time_abs": 156},
        )
        result = run_camera_preflight(camera)
        diagnostic = result["diagnostics"][0]
        assert_true(result["result"] == "INCONCLUSIVE", f"profile mismatch passed: {result}")
        assert_true(diagnostic["code"] == "camera_profile_mismatch", f"wrong profile diagnostic: {result}")
        mismatch = diagnostic["measured"]["mismatched_fields"]["video_exposure_time_abs"]
        assert_true(mismatch == {"measured": 156, "expected": 50}, f"wrong exposure evidence: {result}")
        assert_true(camera.start_calls == 0 and not camera.running, "profile mismatch opened camera")

        wrong_camera = FakeCamera(Path(tmp) / "name", 300)
        wrong_camera.camera_name = "Uncalibrated Camera"
        wrong_result = run_camera_preflight(wrong_camera)
        wrong_diagnostic = wrong_result["diagnostics"][0]
        assert_true(
            wrong_diagnostic["code"] == "camera_profile_mismatch",
            f"wrong camera name passed: {wrong_result}",
        )
        assert_true(
            wrong_diagnostic["measured"]["camera_name"] == "<redacted-name>"
            and wrong_diagnostic["thresholds"]["expected_camera_name"] == "Global Shutter Camera",
            f"camera name diagnostic was not private: {wrong_result}",
        )
        assert_true(wrong_camera.start_calls == 0, "uncalibrated camera name opened camera")


def make_live_args() -> SimpleNamespace:
    return SimpleNamespace(
        port="fixture-port",
        skip_web=False,
        post_upload_settle_seconds=0,
        replay_executable="fixture-replay",
        suite="core",
        blink_profile="steady",
        camera=True,
        duration_seconds=1,
        baud=115200,
        git_sha="2f32ddab989792917b5b3df9206d9751ebfd8289",
        ready_timeout_seconds=1,
        scenario="",
        reader_qualification=False,
    )


def test_collect_refusal_never_opens_product_path_and_pass_continues_once() -> None:
    args = make_live_args()
    initial_target = run_window_module.UsbTarget(args.port, "fixture-serial")
    returned_target = run_window_module.UsbTarget("fixture-reopened-port", initial_target.serial_number)
    events = {"serial": 0, "emulator_start": 0}
    cameras: list[FakeCamera] = []
    pending_profile_updates: list[dict[str, Any]] = []

    class FakeEmulator:
        def __init__(self, *_args: Any, **_kwargs: Any) -> None:
            self.started = False

        def start(self) -> None:
            events["emulator_start"] += 1
            self.started = True

        def health_problem(self) -> str:
            return ""

        def wait_for_transport(self, _timeout_s: float) -> None:
            assert_true(self.started, "idle ownership was checked before emulator start")

        def finish(self, completed: bool) -> dict[str, Any]:
            lifecycle_completed = bool(completed and self.started)
            return {
                "completed": lifecycle_completed,
                "lifecycle_completed": lifecycle_completed,
                "mode": "idle",
            }

    class FakeSerial:
        def __init__(
            self, port: str, _baud: int, _path: Path, timeline: run_window_module.BenchTimeline
        ) -> None:
            assert_true(port == returned_target.port, f"opened the wrong USB port: {port}")
            events["serial"] += 1
            self.boot_marker_count = 0
            self.line_count = 0
            self.timeline = timeline
            self.runtime_identity = None
            self.reset_performed = False
            self.reset_requested_ns: int | None = None
            self.last_receive_ns: int | None = None
            self.boot_lines: list[str] = []
            self.closed = False

        def reset_for_boot(self) -> None:
            request = self.timeline.record("serial_reset_requested", strategy="fixture")
            self.reset_requested_ns = request["host_monotonic_ns"]
            self.reset_performed = True
            self.boot_lines = [
                "ESP-ROM:esp32s3-20210327",
                "rst:0x15 (USB_UART_CHIP_RESET),boot:0xa (SPI_FAST_FLASH_BOOT)",
                "BOOT bootId=42 uptimeMs=2336 reset=USB git=2f32dda image=04904e028",
                "[Boot] Ready gate opened at 2380 ms",
                "[Boot] setup total: 2262 ms",
            ]
            self.timeline.record("serial_reset_completed", strategy="fixture")

        def read_line(self, _timeout: float) -> str:
            time.sleep(min(_timeout, 0.01))
            if self.boot_lines:
                line = self.boot_lines.pop(0)
            else:
                return ""
            received = self.timeline.record("serial_receive", line=line)
            self.last_receive_ns = received["host_monotonic_ns"]
            self.line_count += 1
            if line.startswith("BOOT "):
                self.boot_marker_count += 1
                self.runtime_identity = {
                    "boot_id": 42,
                    "git_sha": "2f32dda",
                    "image_id": "04904e028",
                }
            return line

        def close(self) -> None:
            self.closed = True

    class FakeLease:
        fd = 42

        def __enter__(self) -> FakeLease:
            return self

        def __exit__(self, *_args: Any) -> None:
            pass

    def upload(target: run_window_module.UsbTarget, _skip_web: bool) -> None:
        assert_true(target == initial_target, f"upload received the wrong USB target: {target}")

    originals = {
        "CameraCapture": run_window_module.CameraCapture,
        "V1Emulator": run_window_module.V1Emulator,
        "BenchSerial": run_window_module.BenchSerial,
        "retain_build_upload_artifacts": run_window_module.retain_build_upload_artifacts,
        "run_upload": run_window_module.run_upload,
        "V1RadioLease": run_window_module.V1RadioLease,
    }
    run_window_module.CameraCapture = lambda out, duration: (  # type: ignore[assignment]
        cameras.append(
            FakeCamera(
                out,
                duration,
                profile_updates=pending_profile_updates.pop(0) if pending_profile_updates else None,
            )
        )
        or cameras[-1]
    )
    run_window_module.V1Emulator = FakeEmulator  # type: ignore[assignment]
    run_window_module.BenchSerial = FakeSerial  # type: ignore[assignment]
    run_window_module.retain_build_upload_artifacts = (  # type: ignore[assignment]
        lambda *_args, **_kwargs: {
            "upload_performed": True,
            "expected_runtime_image_id": "04904e028",
            "expected_runtime_image_id_basis": run_window_module.RUNTIME_IMAGE_ID_BASIS,
            "files": [{"name": "firmware.elf", "sha256": "04904e028" + ("0" * 55)}],
            "missing": [],
        }
    )
    run_window_module.run_upload = upload
    run_window_module.V1RadioLease = FakeLease  # type: ignore[assignment]
    try:
        with (
            tempfile.TemporaryDirectory() as tmp,
            patch.object(run_window_module, "DUT_LEASE_PATH", Path(tmp).resolve() / "managed-dut.lock"),
            patch.object(run_window_module, "wait_for_port", autospec=True) as wait_for_port,
            patch.object(run_window_module, "require_usb_target", autospec=True) as require_target,
        ):
            root = Path(tmp).resolve()
            wait_for_port.return_value = initial_target
            pending_profile_updates.append({"video_exposure_time_abs": 156})
            try:
                collect_live(args, root / "profile-mismatch", {})
            except CameraPreflightFailure as exc:
                assert_true(
                    exc.preflight["diagnostics"][0]["code"] == "camera_profile_mismatch",
                    f"wrong collection profile diagnostic: {exc.preflight}",
                )
            else:
                raise AssertionError("non-reference profile entered collection")
            profile_camera = cameras[-1]
            assert_true(profile_camera.start_calls == 0 and not profile_camera.running, "camera opened")
            assert_true(
                events == {"serial": 0, "emulator_start": 0},
                f"profile mismatch entered product path: {events}",
            )

            refused = lambda *_args: detect_display_crop_registration(  # noqa: E731
                rectangle_fixture(0.0, 0.0)
            )
            try:
                with_calibrator(
                    refused,
                    lambda: collect_live(args, root / "refused", {}),
                )
            except CameraPreflightFailure as exc:
                assert_true(
                    exc.preflight["diagnostics"][0]["code"] == "screen_landmark_unreadable",
                    f"wrong unreadable collection diagnostic: {exc.preflight}",
                )
            else:
                raise AssertionError("failed preflight entered collection")
            refused_camera = cameras[-1]
            assert_true(
                not refused_camera.running and refused_camera.abort_calls == 1,
                "camera was not stopped",
            )
            assert_true(
                events == {"serial": 0, "emulator_start": 0},
                f"product path ran: {events}",
            )

            def calibrate(_path: Path, _ffmpeg: str) -> tuple[float, float, dict[str, Any]]:
                return detect_display_crop_registration(registration_fixture(0.0, 0.0))

            wait_for_port.side_effect = [initial_target, returned_target]
            passed = with_calibrator(
                calibrate,
                lambda: collect_live(args, root / "passed", {}),
            )
            assert_true(
                wait_for_port.call_args_list == [call(args.port)] * 3 + [
                    call("", serial_number=initial_target.serial_number)
                ],
                f"wrong USB discovery sequence: {wait_for_port.call_args_list}",
            )
            require_target.assert_called_once_with(returned_target.port, initial_target.serial_number)
            assert_true(
                passed["emulator"]["lifecycle_completed"]
                and passed["emulator"]["completed"],
                f"pass fixture did not cover the managed external window: {passed['emulator']}",
            )
            passed_camera = cameras[-1]
            assert_true(
                passed_camera.start_calls == 1 and passed_camera.stop_calls == 1,
                "pass did not continue once",
            )
            assert_true(
                passed_camera.health_checks > 0,
                "camera health was not checked during external collection",
            )
            assert_true(
                events == {"serial": 1, "emulator_start": 1},
                f"wrong pass lifecycle: {events}",
            )

    finally:
        for name, value in originals.items():
            setattr(run_window_module, name, value)


def test_capture_identity_owns_preflight_and_smoke_has_no_product_dependencies() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        camera_dir = root / "replay" / "camera"
        camera_dir.mkdir(parents=True)
        names = {
            "video": "evidence_exp50.mov",
            "frame_timing": "frame_timing.ndjson",
            "video_timing_verification": "video_timing_verification.json",
            "session_start_still": "session_start_exp50.jpg",
            "bright_still": "final_auto.jpg",
            "dim_still": "final_profile.jpg",
        }
        for name in names.values():
            (camera_dir / name).write_bytes(name.encode("ascii"))
        preflight_path = camera_dir / "camera_preflight.json"
        preflight_path.write_text(
            json.dumps(
                {
                    "schema_version": 2,
                    "kind": "bench_camera_preflight",
                    "result": "PASS",
                    "registration": {
                        "transform": {
                            "kind": "dynamic_similarity",
                            "scale": 1.1,
                            "crop_fractions": [0.2, 0.3, 0.57, 0.42],
                        }
                    },
                }
            ),
            encoding="utf-8",
        )
        camera_result = {
            "result": "CAPTURED",
            "camera_name": "Global Shutter Camera",
            "camera_device_index": 0,
            "profile": {"video_exposure_time_abs": 50},
            "expected_duration_seconds": 300,
            "video_duration_seconds": 300.0,
            "video_timing_verification_result": {"status": "verified"},
            "profile_validation": {"result": "PASS"},
            "errors": [],
            **names,
        }
        first = build_capture_manifest(
            camera_dir=camera_dir,
            camera_result=camera_result,
            suite="replay",
        )
        assert_true(
            first["preflight"]["sha256"]
            == hashlib.sha256(preflight_path.read_bytes()).hexdigest(),
            "manifest lost preflight hash",
        )
        assert_true(
            first["preflight"]["registration"]["transform"]["crop_fractions"]
            == [0.2, 0.3, 0.57, 0.42],
            "manifest lost transform",
        )
        payload = json.loads(preflight_path.read_text(encoding="utf-8"))
        payload["registration"]["transform"]["crop_fractions"][0] = 0.21
        preflight_path.write_text(json.dumps(payload), encoding="utf-8")
        second = build_capture_manifest(
            camera_dir=camera_dir,
            camera_result=camera_result,
            suite="replay",
        )
        assert_true(first["capture_id"] != second["capture_id"], "preflight change did not change capture_id")

        smoke_dir = root / "smoke"
        made: list[FakeCamera] = []

        def factory(out_dir: Path, duration: int) -> FakeCamera:
            camera = FakeCamera(out_dir, duration, smoke_capture_ok=True)
            made.append(camera)
            return camera

        smoke, code = with_calibrator(
            lambda _path, _ffmpeg: detect_display_crop_registration(registration_fixture(0.0, 0.0)),
            lambda: run_camera_smoke(smoke_dir, camera_factory=factory, sleep=lambda _seconds: None),
        )
        assert_true(code == 0 and smoke["result"] == "PASS", f"standalone smoke failed: {smoke}")
        assert_true(smoke["schema_version"] == 2, f"smoke schema did not own its bytes: {smoke}")
        assert_true(
            smoke["camera"]
            == {
                "name": "Global Shutter Camera",
                "device_index": 0,
                "profile": made[0].profile(),
            },
            f"standalone smoke lost fixed camera metadata: {smoke}",
        )
        assert_true(
            set(smoke["artifacts"])
            == {"preflight", "session_start_still", "video", "camera_result"},
            f"standalone smoke has incomplete ownership: {smoke}",
        )
        for name, entry in smoke["artifacts"].items():
            path = smoke_dir / entry["path"]
            assert_true(Path(entry["path"]).name == entry["path"], f"unsafe {name} path: {entry}")
            assert_true(entry["size_bytes"] == path.stat().st_size > 0, f"wrong {name} size: {entry}")
            assert_true(
                entry["sha256"] == hashlib.sha256(path.read_bytes()).hexdigest(),
                f"wrong {name} hash: {entry}",
            )
        assert_true(
            smoke["preflight"]["path"] == smoke["artifacts"]["preflight"]["path"]
            and smoke["preflight"]["sha256"] == smoke["artifacts"]["preflight"]["sha256"],
            f"preflight summary disagrees with owned bytes: {smoke}",
        )
        assert_true(made[0].start_calls == 1 and made[0].stop_calls == 1, "smoke lifecycle was duplicated")


def test_smoke_interrupt_stops_recorder_during_admission_and_recording() -> None:
    for phase in ("start", "registration", "recording"):
        with tempfile.TemporaryDirectory() as tmp:
            made: list[FakeCamera] = []

            class InterruptedCamera(FakeCamera):
                def start(self) -> bool:
                    started = super().start()
                    if phase == "start":
                        raise KeyboardInterrupt
                    return started

            def factory(out_dir: Path, duration: int) -> FakeCamera:
                camera = InterruptedCamera(out_dir, duration, smoke_capture_ok=True)
                made.append(camera)
                return camera

            def calibrate(_path: Path, _ffmpeg: str) -> tuple[float, float, dict[str, Any]]:
                if phase == "registration":
                    raise KeyboardInterrupt
                return 0.0, 0.0, {}

            def interrupted_sleep(_seconds: float) -> None:
                raise KeyboardInterrupt

            try:
                with_calibrator(
                    calibrate,
                    lambda: run_camera_smoke(
                        Path(tmp) / "smoke", camera_factory=factory, sleep=interrupted_sleep
                    ),
                )
            except KeyboardInterrupt:
                pass
            else:
                raise AssertionError(f"{phase} interrupt was swallowed")
            assert_true(
                made[0].stop_calls == 1 and not made[0].running,
                f"{phase} interrupt left the admitted recorder running",
            )
            assert_true(not (Path(tmp) / "smoke" / "camera_smoke.json").exists(),
                        "interrupted smoke published a completed result")


def test_smoke_cli_refuses_reused_directory_without_changing_owned_evidence() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        smoke_dir = root / "smoke"
        with patch.object(preflight_module, "calibrate_display_crop",
                          return_value=(0, 0, {"result": "PASS"})):
            original, code = run_camera_smoke(
                smoke_dir,
                camera_factory=lambda out, duration: FakeCamera(out, duration, smoke_capture_ok=True),
                sleep=lambda _seconds: None)
        assert_true(code == 0, "initial synthetic smoke did not pass")
        before = {path.name: path.read_bytes() for path in smoke_dir.iterdir()}
        for entry in original["artifacts"].values():
            assert_true(hashlib.sha256(before[entry["path"]]).hexdigest() == entry["sha256"],
                        "initial smoke artifact hash differs")
        # Missing external tools makes the real CLI stop before camera discovery.
        environment = {**os.environ, "PATH": str(root / "no-tools"),
                       "BENCH_UVC_UTIL": str(root / "no-uvc-tool")}

        def invoke(directory: Path) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [sys.executable, str(ROOT / "scripts/bench/camera_preflight.py"),
                 "--out-dir", str(directory)], env=environment, capture_output=True,
                text=True, timeout=15)

        control_dir = root / "new-smoke"
        control = invoke(control_dir)
        result = json.loads((control_dir / "camera_result.json").read_text())
        assert_true(control.returncode == 3 and result["result"] == "CAPTURE_FAILED",
                    "new output did not preserve its ordinary capture-start failure")
        retry = invoke(smoke_dir)
        after = {path.name: path.read_bytes() for path in smoke_dir.iterdir()}
        assert_true(after == before, "smoke retry changed existing evidence")
        assert_true(retry.returncode == 3 and "refusing to reuse" in retry.stdout,
                    f"smoke retry did not report output refusal: {retry.stdout} {retry.stderr}")
        with patch.object(preflight_module, "run_camera_preflight") as start:
            try:
                run_camera_smoke(smoke_dir)
            except FileExistsError:
                pass
            else:
                raise AssertionError("existing smoke directory was admitted")
            start.assert_not_called()


def test_prepared_camera_is_scoped_and_rejects_changes() -> None:
    import camera_capture
    from contextvars import Context

    with tempfile.TemporaryDirectory() as temp, patch.object(camera_capture, "recorder_command") as fallback:
        source = Path(temp) / "camera.swift"
        binary = Path(temp) / "recorder"
        source.write_bytes(b"source")
        binary.write_bytes(b"build")
        fallback.return_value = ["swift", str(source), "--self-test-timing"]

        def command() -> list[str]:
            return camera_capture._camera_command("swift", source, "--self-test-timing")

        for target in (binary, source):
            original = target.read_bytes()
            try:
                with camera_capture.compiled_camera_recorder(
                    binary, hashlib.sha256(source.read_bytes()).hexdigest(), hashlib.sha256(binary.read_bytes()).hexdigest()
                ):
                    assert_true(command() == [str(binary), "--self-test-timing"], "prepared recorder lost its arguments")
                    assert_true(Context().run(command) == fallback.return_value, "another context inherited the recorder")
                    target.write_bytes(b"changed")
                    command()
                    raise AssertionError("changed recorder was accepted")
            except RuntimeError as exc:
                assert_true("changed after preflight" in str(exc), str(exc))
            target.write_bytes(original)
            assert_true(command() == fallback.return_value, "recorder selection survived a failed capture")


def main() -> int:
    test_prepared_camera_is_scoped_and_rejects_changes()
    test_video_gain_is_configured_reported_and_validated()
    test_profile_is_written_idle_and_verified_in_the_live_session()
    test_recorder_failure_takes_precedence_over_delayed_readiness()
    test_dynamic_fixture_records_crop_exposure_and_hash()
    test_reseated_dut_position_and_scale_are_applied_before_capture()
    test_registration_refusal_codes_are_precise()
    test_decode_and_start_failures_stop_cleanly()
    test_profile_mismatch_refuses_before_camera_start()
    test_collect_refusal_never_opens_product_path_and_pass_continues_once()
    test_capture_identity_owns_preflight_and_smoke_has_no_product_dependencies()
    test_smoke_interrupt_stops_recorder_during_admission_and_recording()
    test_smoke_cli_refuses_reused_directory_without_changing_owned_evidence()
    print("camera preflight tests passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
