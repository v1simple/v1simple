"""No-flash camera and generated-BLE adapters for the behavior bench.

The caller owns USB and DUT configuration. This module never opens a serial
port, builds firmware, uploads, or changes a DUT setting. Notification acceptance
is a host observation; only the camera establishes the visible DUT response.
"""
from __future__ import annotations

import bisect
from collections import deque
from fractions import Fraction
import hashlib
import json
import math
import os
from pathlib import Path
import pty
import re
import selectors
import signal
import subprocess
import sys
import time
from typing import Any, Callable

BENCH_DIR = Path(__file__).resolve().parent
if str(BENCH_DIR) not in sys.path:
    sys.path.insert(0, str(BENCH_DIR))

from camera_artifacts import (build_capture_manifest, camera_recording, load_capture_manifest,
                              publish_capture_manifest, verify_capture_files)
from camera_capture import CameraCapture
from camera_preflight import run_camera_preflight
from camera_timing import load_frame_sidecar
from run_window import V1RadioLease

AUTHORED_REPLAY_SCENARIOS = frozenset(("audio", "warning", "jbv1", "jbv1-timing", "jbv1-programming"))
NATIVE_DECODE_TIMEOUT_SECONDS = 240


class CaptureError(RuntimeError):
    """Acquisition is incomplete; this does not by itself establish a DUT fault."""


def _write_json(path: Path, value: Any) -> None:
    with path.open("x", encoding="utf-8") as handle:
        json.dump(value, handle, indent=2, sort_keys=True, allow_nan=False)
        handle.write("\n")


class CaptureSession:
    """One admitted camera session, retained through mode changes and reboots."""

    def __init__(self, out_dir: Path, expected_duration_s: int = 1, *,
                 camera_factory: Callable[..., Any] = CameraCapture,
                 preflight: Callable[..., Any] = run_camera_preflight,
                 clock_ns: Callable[[], int] = time.monotonic_ns):
        self.out_dir = Path(out_dir).resolve()
        self.out_dir.mkdir(parents=True, mode=0o700, exist_ok=False)
        self.clock_ns = clock_ns
        self.camera = camera_factory(self.out_dir, expected_duration_s)
        self._preflight = preflight
        self.preflight: dict[str, Any] | None = None
        self.result: dict[str, Any] | None = None
        self._markers = (self.out_dir / "behavior_markers.ndjson").open("x", encoding="utf-8")
        self._started = False

    def start(self) -> dict[str, Any]:
        if self._started or self.result is not None:
            raise CaptureError("camera session cannot be started twice")
        self._started = True
        try:
            camera_recording(self, True)
            self.preflight = self._preflight(self.camera)
            if self.preflight.get("result") != "PASS":
                diagnostics = self.preflight.get("diagnostics") or []
                first = diagnostics[0] if diagnostics else {}
                detail = first.get("message", "camera registration/profile did not pass")
                errors = (first.get("measured") or {}).get("errors") or []
                if errors:
                    detail += f": {errors[0]}"
                raise CaptureError(detail)
            self.mark("camera_admitted")
            return self.preflight
        except BaseException:
            self.finish(False)
            raise

    def mark(self, name: str, **metadata: Any) -> dict[str, Any]:
        if self.result is not None or self._markers.closed:
            raise CaptureError("cannot mark a finished camera session")
        if not isinstance(name, str) or not name or "host_monotonic_ns" in metadata or "event" in metadata:
            raise ValueError("invalid camera marker")
        record = {"event": name, "host_monotonic_ns": self.clock_ns(), **metadata}
        self._markers.write(json.dumps(record, sort_keys=True, allow_nan=False) + "\n")
        self._markers.flush()
        return record

    def health_problem(self) -> str:
        if self.result is not None:
            return "camera session has finished"
        return self.camera.health_problem() if self._started else "camera session has not started"

    def _publish_result(self, result: dict[str, Any], completed: bool) -> dict[str, Any]:
        if result.get("result") == "CAPTURED":
            manifest = build_capture_manifest(camera_dir=self.out_dir,
                                              camera_result=result, suite="replay")
            path, _ = publish_capture_manifest(self.out_dir, manifest)
            result = {**result, "capture_manifest": path.name,
                      "capture_id": manifest["capture_id"],
                      "preflight": "camera_preflight.json"}
        return {**result, "collection_completed": bool(completed)}

    def _after_recording(self, callback: Callable[[], None]) -> Callable[[], None]:
        def recovered():
            # Recovery may itself wait on a previously queued movie hash.
            camera_recording(self, False)
            callback()
        return recovered

    def release(self, completed: bool, *, after_recording: Callable[[], None] | None = None) -> None:
        """Return hardware synchronously before scheduling file-only finalization."""
        if self.result is not None:
            if after_recording:
                after_recording()
            return
        self._released_completed = bool(completed)
        try:
            callback = self._after_recording(after_recording) if after_recording else None
            self.camera.release(after_recording=callback)
            self._released = True
        finally:
            camera_recording(self, False)
            self._markers.close()

    def finalize(self) -> dict[str, Any]:
        """Publish complete media evidence after positive synchronous release."""
        if self.result is not None:
            return self.result
        if not getattr(self, "_released", False):
            raise CaptureError("camera session must be released before offline finalization")
        try:
            self.result = self._publish_result(self.camera.finalize(self._released_completed),
                                               self._released_completed)
        except Exception as exc:
            self.result = {"result": "CAPTURE_FAILED", "errors": [str(exc)]}
        _write_json(self.out_dir / "behavior_capture_result.json", self.result)
        return self.result

    def finish(self, completed: bool, *, after_recording: Callable[[], None] | None = None) -> dict[str, Any]:
        if self.result is not None:
            if after_recording:
                after_recording()
            return self.result
        if getattr(self, "_released", False):
            if after_recording:
                after_recording()
            return self.finalize()
        try:
            try:
                result = (self.camera.stop(completed, after_recording=self._after_recording(after_recording))
                          if after_recording else self.camera.stop(completed))
            finally:
                camera_recording(self, False)
            self.result = self._publish_result(result, completed)
        except Exception as exc:
            self.result = {"result": "CAPTURE_FAILED", "errors": [str(exc)]}
        finally:
            self._markers.close()
        _write_json(self.out_dir / "behavior_capture_result.json", self.result)
        return self.result


def _nearest(values: list[float | int], value: float | int) -> int:
    at = bisect.bisect_left(values, value)
    candidates = [index for index in (at - 1, at) if 0 <= index < len(values)]
    if not candidates:
        raise CaptureError("camera has no written frames")
    return min(candidates, key=lambda index: abs(values[index] - value))


def decode_original_frame(video: Path, when: float) -> tuple[float, Any]:
    """Use the existing reader's decode contract with a bounded media process."""
    import numpy as np
    from read_replay_fields import PTS_TIME
    command = ["ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "info",
               "-ss", f"{when:.6f}", "-i", str(video), "-frames:v", "1",
               "-vf", "showinfo", "-pix_fmt", "rgb24", "-f", "rawvideo", "-"]
    result = subprocess.run(command, check=True, capture_output=True, timeout=30)
    match = PTS_TIME.search(result.stderr.decode(errors="replace"))
    if not match or len(result.stdout) != 1280 * 720 * 3:
        raise CaptureError("original camera frame could not be decoded")
    actual = when + float(match.group(1))
    if not math.isfinite(actual) or abs(actual - when) > .020:
        raise CaptureError("decoded camera frame is more than 20 ms from selection")
    return actual, np.frombuffer(result.stdout, dtype=np.uint8).reshape((720, 1280, 3))


def decode_original_frames(video: Path, times: list[float]) -> list[tuple[float, Any]]:
    """Decode a bounded group of sparse samples in one media process.

    Selection uses the same six-decimal input seek as the single-frame reader.
    Absolute decoded PTS are retained and checked by RecordedFrames against the
    verified source timeline. This never replaces full-movie verification.
    """
    import numpy as np

    if (not times or len(times) > 16 or any(not math.isfinite(t) or t < 0 for t in times)
            or any(b <= a for a, b in zip(times, times[1:]))):
        raise ValueError("batched frame times must be increasing, nonnegative and bounded")
    targets = [float(f"{when:.6f}") for when in times]
    if any(b <= a for a, b in zip(targets, targets[1:])):
        raise CaptureError("rounded frame selections are repeated or backwards")
    # The input seek is rounded to microseconds, while source PTS can be finer.
    # Admit the same source exposure across that rounding boundary.
    thresholds = [when - .000001 for when in times]
    terms = [f"gte(t,{thresholds[0]:.9f})*isnan(prev_selected_t)"]
    terms.extend(f"gte(t,{when:.9f})*lt(prev_selected_t,{when:.9f})" for when in thresholds[1:])
    command = ["ffmpeg", "-nostdin", "-hide_banner", "-nostats", "-loglevel", "info",
               "-copyts", "-ss", f"{targets[0]:.6f}",
               "-t", f"{targets[-1] - targets[0] + .05:.6f}", "-i", str(video),
               "-vf", "select='" + "+".join(terms) + "',format=rgb24,showinfo",
               "-frames:v", str(len(times)), "-fps_mode", "passthrough",
               "-an", "-f", "rawvideo", "-"]
    try:
        result = subprocess.run(command, check=True, capture_output=True, timeout=30)
    except (subprocess.SubprocessError, OSError) as exc:
        raise CaptureError("batched original camera frames could not be decoded") from exc
    frame_bytes = 1280 * 720 * 3
    if len(result.stdout) != len(times) * frame_bytes:
        raise CaptureError("batched decoder did not return every requested original frame")
    timebase = None
    decoded = []
    for line in result.stderr.decode(errors="replace").splitlines():
        match = re.search(r"config in time_base:\s*(\d+)/(\d+)", line)
        if match:
            numerator, denominator = int(match[1]), int(match[2])
            if numerator <= 0 or denominator <= 0:
                raise CaptureError("batched decoder time base is invalid")
            value = Fraction(numerator, denominator)
            if timebase is not None and timebase != value:
                raise CaptureError("batched decoder time base changed")
            timebase = value
        match = re.search(r"n:\s*(\d+)\s+pts:\s*(-?\d+).*?fmt:(\w+).*?s:(\d+)x(\d+)", line)
        if not match:
            continue
        number, pts, fmt, width, height = match.groups()
        index = len(decoded)
        if (timebase is None or int(number) != index or index >= len(times)
                or fmt != "rgb24" or (int(width), int(height)) != (1280, 720)):
            raise CaptureError("batched decoder frame identity is invalid")
        actual = float(int(pts) * timebase)
        if abs(actual - times[index]) > .020:
            raise CaptureError("batched decoded frame is more than 20 ms from selection")
        data = memoryview(result.stdout)[index * frame_bytes:(index + 1) * frame_bytes]
        decoded.append((actual, np.frombuffer(data, dtype=np.uint8).reshape((720, 1280, 3))))
    if len(decoded) != len(times):
        raise CaptureError("batched decoder lacks complete original PTS evidence")
    return decoded


class RecordedFrames:
    """Read original frames only after the retained capture has been verified."""

    def __init__(self, camera_dir: Path, *, decoder: Callable[..., Any] | None = None):
        self.camera_dir = Path(camera_dir)
        self.manifest = load_capture_manifest(self.camera_dir / "capture_manifest.json")
        verify_capture_files(self.camera_dir, self.manifest)
        artifacts = self.manifest["identity"]["artifacts"]
        self.video = self.camera_dir / artifacts["video"]["path"]
        self.rows = [row for row in load_frame_sidecar(
            self.camera_dir / artifacts["frame_timing"]["path"]) if row["status"] == "written"]
        self.host = [row["host_capture_ns"] for row in self.rows]
        self.pts = [row["video_pts_value"] / row["video_pts_timescale"] for row in self.rows]
        if not self.rows or any(b <= a for a, b in zip(self.host, self.host[1:])):
            raise CaptureError("camera has no strictly increasing written-frame timeline")
        if decoder is None:
            decoder = decode_original_frame
        self.decoder = decoder
        self.registration = self.manifest["preflight"]["registration"]

    def decoded_samples(self, start_ns: int, end_ns: int, step_s: float = .2, *,
                        progress: Callable[[int, int], None] | None = None) -> list[dict[str, Any]]:
        if not (type(start_ns) is int and type(end_ns) is int and 0 <= start_ns < end_ns):
            raise ValueError("frame interval must be increasing integer host nanoseconds")
        if not math.isfinite(step_s) or not 0 < step_s <= .2:
            raise ValueError("frame step must be positive and at most 0.2 seconds")
        step_ns = round(step_s * 1e9)
        if step_ns < 1 or (end_ns - start_ns) / step_ns > 2000:
            raise ValueError("requested frame window is too large")
        if start_ns < self.host[0] or end_ns > self.host[-1]:
            raise CaptureError("requested camera interval is outside the capture")
        count = math.ceil((end_ns - start_ns) / step_ns)
        requested = [start_ns + round(index * (end_ns - start_ns) / count)
                     for index in range(count + 1)]
        indices = [_nearest(self.host, target) for target in requested]
        if any(abs(self.host[index] - target) > 20_000_000
               for index, target in zip(indices, requested)):
            raise CaptureError("camera has a gap at a requested observation")
        samples = []
        for begin in range(0, len(requested), 16):
            positions = indices[begin:begin + 16]
            targets = requested[begin:begin + 16]
            times = [self.pts[index] for index in positions]
            if self.decoder is decode_original_frame and all(b > a for a, b in zip(times, times[1:])):
                decoded = decode_original_frames(self.video, times)
            else:
                decoded = [self.decoder(self.video, when) for when in times]
            for target, (actual_pts, rgb) in zip(targets, decoded, strict=True):
                actual_index = _nearest(self.pts, actual_pts)
                if abs(actual_pts - self.pts[actual_index]) > .00001:
                    raise CaptureError("decoded frame does not match the verified camera timeline")
                actual_ns = self.host[actual_index]
                if abs(actual_ns - target) > 20_000_000:
                    raise CaptureError("decoded frame is more than 20 ms from the requested observation")
                if samples and actual_ns <= samples[-1]["host_monotonic_ns"]:
                    raise CaptureError("decoder returned a repeated or backwards frame")
                samples.append({"host_monotonic_ns": actual_ns, "requested_host_monotonic_ns": target,
                                "video_pts_seconds": self.pts[actual_index], "rgb": rgb})
                if progress:
                    progress(len(samples), len(requested))
        return samples

    def warning_presence(self, start_ns: int, end_ns: int) -> list[dict[str, Any]]:
        """Read warning presence on every original exposure with strict coverage."""
        from read_replay_fields import registered_pixels

        def presence(rgb, registration):
            center = registered_pixels(rgb, registration)[230:375, 450:880]
            return {"center_lit_pixels": int((center.max(axis=2) >= 35).sum())}

        return self.native_observations(start_ns, end_ns, presence)

    def native_observations(self, start_ns: int, end_ns: int,
                            observe: Callable[..., dict[str, Any]], *,
                            allow_missing: bool = False,
                            frame_outputs: dict[int, Path] | None = None) -> list[dict[str, Any]]:
        """Decode each retained exposure once, matching exact source PTS.

        The observer sees pixels and registration only. Scalar observations retain
        original frame identities; full RGB buffers are discarded immediately.
        Warning cadence requires consecutive exposures. An onset reader may retain
        a source gap only to widen or withdraw its timing bound; allowing a gap
        here never relaxes manifest integrity or the overall capture-quality gate.
        """
        import numpy as np

        if not (
            type(start_ns) is int
            and type(end_ns) is int
            and 0 <= start_ns < end_ns
            and end_ns - start_ns <= 12_000_000_000
        ):
            raise ValueError("native warning window must be increasing and at most 12 seconds")
        if start_ns < self.host[0] or end_ns > self.host[-1]:
            raise CaptureError("native warning window is outside the capture")
        first = bisect.bisect_left(self.host, start_ns)
        last = bisect.bisect_right(self.host, end_ns)
        selected = self.rows[first:last]
        if (
            len(selected) < 3
            or len(selected) > 3000
            or selected[0]["host_capture_ns"] - start_ns > 10_000_000
            or end_ns - selected[-1]["host_capture_ns"] > 10_000_000
            or any(
                b["frame_seq"] <= a["frame_seq"]
                or b["host_capture_ns"] <= a["host_capture_ns"]
                or (not allow_missing and (
                    b["frame_seq"] != a["frame_seq"] + 1
                    or b["host_capture_ns"] - a["host_capture_ns"] > 10_000_000))
                for a, b in zip(selected, selected[1:])
            )
        ):
            raise CaptureError("native warning window has a missing source frame or timing gap")
        frame_outputs = {} if frame_outputs is None else frame_outputs
        if (not isinstance(frame_outputs, dict) or len(frame_outputs) > 12
                or any(type(sequence) is not int or sequence not in {row["frame_seq"] for row in selected}
                       for sequence in frame_outputs)):
            raise ValueError("native witness selection must name at most twelve selected source frames")
        outputs = {sequence: Path(path) for sequence, path in frame_outputs.items()}
        if (len(set(outputs.values())) != len(outputs) or any(
                not path.parent.is_dir() or path.exists() or path.is_symlink()
                or any(parent.is_symlink() for parent in path.parents) for path in outputs.values())):
            raise ValueError("native witness output must use distinct new files in unlinked directories")
        encoded_witnesses = {}
        low = selected[0]["video_pts_value"] / selected[0]["video_pts_timescale"]
        high = selected[-1]["video_pts_value"] / selected[-1]["video_pts_timescale"]
        seek = max(0.0, low - 0.05)
        command = [
            "ffmpeg",
            "-nostdin",
            "-hide_banner",
            "-nostats",
            "-loglevel",
            "info",
            "-copyts",
            "-ss",
            f"{seek:.9f}",
            "-t",
            f"{high - seek + 0.05:.9f}",
            "-i",
            str(self.video),
            "-vf",
            f"select='between(t,{low - 1e-7:.9f},{high + 1e-7:.9f})',format=rgb24,showinfo",
            "-fps_mode",
            "passthrough",
            "-an",
            "-f",
            "rawvideo",
            "-",
        ]
        process = subprocess.Popen(
            command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0
        )
        deadline = time.monotonic() + NATIVE_DECODE_TIMEOUT_SECONDS
        frame_bytes = 1280 * 720 * 3
        pixels = bytearray()
        lines = bytearray()
        pending = deque()
        results = []
        timebase = None
        metadata_count = 0
        selector = selectors.DefaultSelector()
        for stream in (process.stdout, process.stderr):
            os.set_blocking(stream.fileno(), False)
            selector.register(stream, selectors.EVENT_READ)
        time_pattern = re.compile(r"config in time_base: (\d+)/(\d+),")
        frame_pattern = re.compile(
            r"\bn:\s*(\d+) pts:\s*(-?\d+) pts_time:.*? fmt:(\w+).*? s:(\d+)x(\d+)\b"
        )
        try:
            while selector.get_map():
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise CaptureError(f"native warning decoder exceeded {NATIVE_DECODE_TIMEOUT_SECONDS} seconds")
                events = selector.select(min(remaining, 1.0))
                for key, _ in events:
                    stream = key.fileobj
                    data = os.read(stream.fileno(), 65536)
                    if not data:
                        selector.unregister(stream)
                        continue
                    if stream is process.stdout:
                        pixels.extend(data)
                    else:
                        lines.extend(data)
                        while b"\n" in lines:
                            raw, _, tail = lines.partition(b"\n")
                            lines = bytearray(tail)
                            line = raw.decode(errors="replace")
                            match = time_pattern.search(line)
                            if match:
                                value = Fraction(int(match[1]), int(match[2]))
                                if timebase is not None and timebase != value:
                                    raise CaptureError("native warning decoder time base changed")
                                timebase = value
                            match = frame_pattern.search(line)
                            if match:
                                seq, pts, fmt, width, height = match.groups()
                                if (
                                    timebase is None
                                    or int(seq) != metadata_count
                                    or fmt != "rgb24"
                                    or (int(width), int(height)) != (1280, 720)
                                    or metadata_count >= len(selected)
                                ):
                                    raise CaptureError(
                                        "native warning decoder frame metadata is invalid"
                                    )
                                source = selected[metadata_count]
                                if int(pts) * timebase != Fraction(
                                    source["video_pts_value"], source["video_pts_timescale"]
                                ):
                                    raise CaptureError(
                                        "native warning decoded PTS differs from the verified source frame"
                                    )
                                pending.append(metadata_count)
                                metadata_count += 1
                    if len(lines) > 65536 or len(pixels) > frame_bytes * 2 or len(pending) > 32:
                        raise CaptureError("native warning decoder exceeded its bounded buffers")
                    while len(pixels) >= frame_bytes and pending:
                        index = pending.popleft()
                        if index != len(results):
                            raise CaptureError("native warning decoder frame order changed")
                        rgb = np.frombuffer(bytes(pixels[:frame_bytes]), dtype=np.uint8).reshape(
                            (720, 1280, 3)
                        )
                        del pixels[:frame_bytes]
                        observed = observe(rgb, self.registration)
                        if not isinstance(observed, dict) or any(key in observed for key in (
                            "host_monotonic_ns", "video_pts_seconds", "frame_seq", "source_frame", "saved_frame"
                        )):
                            raise CaptureError("native observer changed source frame identity")
                        source = selected[index]
                        if source["frame_seq"] in outputs:
                            from io import BytesIO
                            from PIL import Image
                            encoded = BytesIO()
                            Image.fromarray(rgb).save(encoded, format="PNG")
                            encoded_witnesses[source["frame_seq"]] = encoded.getvalue()
                        results.append(
                            {
                                "host_monotonic_ns": source["host_capture_ns"],
                                "video_pts_seconds": source["video_pts_value"]
                                / source["video_pts_timescale"],
                                "frame_seq": source["frame_seq"],
                                "source_frame": source,
                                **observed,
                            }
                        )
            code = process.wait(timeout=max(0.01, deadline - time.monotonic()))
            if (
                code
                or pixels
                or pending
                or metadata_count != len(selected)
                or len(results) != len(selected)
            ):
                raise CaptureError("native warning decoding ended without every verified frame")
        finally:
            selector.close()
            if process.poll() is None:
                process.kill()
            process.wait()
            process.stdout.close()
            process.stderr.close()
        # Publish only after every decoded exposure has matched its retained
        # source PTS and the complete decoder process has succeeded.
        for row in results:
            sequence = row["frame_seq"]
            if sequence in outputs:
                data, path = encoded_witnesses[sequence], outputs[sequence]
                descriptor = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
                with os.fdopen(descriptor, "wb") as handle:
                    handle.write(data)
                row["saved_frame"] = {"path": str(path), "size_bytes": len(data),
                                      "sha256": hashlib.sha256(data).hexdigest(),
                                      "format": "PNG", "width": 1280, "height": 720,
                                      "pixel_source": "exact decoded original RGB; no registration or annotation applied"}
        return results


def is_clear_notification(event: dict[str, Any]) -> bool:
    """Accept only checksum-valid canonical broadcast count-zero row acceptance."""
    if event.get("state") != "notification_accepted" or event.get("characteristic") != "B2CE":
        return False
    try:
        raw = bytes.fromhex(event.get("payloadHex", ""))
    except (TypeError, ValueError):
        return False
    return (len(raw) == 14 and raw[:5] == bytes.fromhex("AAD8EA4308")
            and raw[5:12] == bytes(7) and raw[-1] == 0xAB
            and raw[-2] == sum(raw[:-2]) % 256
            and type(event.get("hostMonotonicNs")) is int and event["hostMonotonicNs"] > 0)


def phase_intervals(events: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Actual request-time phase intervals; delivery acceptance remains separate."""
    result: list[dict[str, Any]] = []
    for event in events:
        if event.get("state") != "stimulus_requested":
            continue
        name = event.get("expected", {}).get("phase")
        now = event.get("requestedHostMonotonicNs")
        if not isinstance(name, str) or type(now) is not int:
            raise CaptureError("stimulus event has no phase/time")
        if result and now < result[-1]["last_request_ns"]:
            raise CaptureError("stimulus request time moved backwards")
        # A restart has new source index zero, even when the phase name is equal.
        if not result or result[-1]["phase"] != name or event.get("sourceIndex") == 0:
            if result:
                result[-1]["end_ns"] = now
            result.append({"phase": name, "start_ns": now, "last_request_ns": now,
                           "first_stimulus_sequence": event.get("stimulusSequence"),
                           "end_ns": None})
        else:
            result[-1]["last_request_ns"] = now
    return result


def verified_replay_delivery(result: dict[str, Any], scenario_path: Path) -> dict[str, Any]:
    """Pin complete authored runs to accepted bytes and table-completion times.

    This is host notification acceptance, never a DUT receipt acknowledgement.
    The resolved scenario is checked against its recorded hash and every requested
    sample, including alert projection: a detector setting that filters an authored
    band makes this observation incomplete instead of silently reducing coverage.
    """
    def require(condition: bool, reason: str) -> None:
        if not condition:
            raise CaptureError("Replay delivery evidence incomplete: " + reason)

    require(result.get("lifecycle_completed") is True, "lifecycle did not complete")
    raw = Path(scenario_path).read_bytes()
    require(len(raw) <= 8_000_000, "resolved scenario exceeds read bound")
    document = json.loads(raw)
    require(isinstance(document, dict) and document.get("schemaVersion") == 2,
            "unsupported resolved scenario")
    samples = document.get("samples")
    require(isinstance(samples, list) and 0 < len(samples) <= 10_000, "invalid scenario samples")
    digest = hashlib.sha256(raw).hexdigest()
    events = result.get("events")
    require(isinstance(events, list) and 0 < len(events) <= 200_000
            and all(isinstance(event, dict) for event in events), "invalid event stream")
    resolved = [event for event in events if event.get("state") == "scenario_resolved"]
    configured = [event for event in events if event.get("state") == "configured"]
    require(len(resolved) == len(configured) == 1, "scenario identity is missing or repeated")
    require(resolved[0].get("sha256") == configured[0].get("scenarioSha256") == digest
            and resolved[0].get("byteCount") == len(raw)
            and resolved[0].get("sampleCount") == configured[0].get("totalSamples") == len(samples)
            and resolved[0].get("origin") == configured[0].get("scenarioOrigin") == document.get("origin"),
            "resolved scenario hash/count/origin does not match configuration")
    require(configured[0].get("blinkProfile") == "steady", "steady blink policy was not recorded")
    require(not any(event.get("state") in ("notification_dropped", "notification_skipped")
                    for event in events), "notification was dropped or skipped")
    requests = [event for event in events if event.get("state") == "stimulus_requested"]
    require(bool(requests) and len(requests) % len(samples) == 0, "authored run is truncated")
    runs = len(requests) // len(samples)
    complete_count = sum(event.get("state") == "complete" for event in events)
    require(complete_count == result.get("complete_count") == runs, "completion count does not match authored runs")

    accepted: dict[tuple[int, int], dict[str, Any]] = {}
    accepted_global: set[int] = set()
    previous_accept_ns = 0
    for event in events:
        if event.get("state") != "notification_accepted":
            continue
        when, global_sequence = event.get("hostMonotonicNs"), event.get("globalTxSequence")
        require(type(when) is int and when > 0 and when >= previous_accept_ns
                and type(global_sequence) is int and global_sequence > 0
                and global_sequence not in accepted_global, "invalid acceptance time or duplicate identity")
        previous_accept_ns = when
        accepted_global.add(global_sequence)
        sequence, ordinal = event.get("stimulusSequence"), event.get("emissionOrdinal")
        if sequence is None and ordinal is None:
            continue  # Session replies and the automatic terminal clear are not authored samples.
        require(type(sequence) is int and sequence > 0 and type(ordinal) is int and ordinal >= 0,
                "partial stimulus acceptance identity")
        key = (sequence, ordinal)
        require(key not in accepted, "repeated stimulus acceptance")
        accepted[key] = event

    phases: list[dict[str, Any]] = []
    previous_request_ns = previous_table_ns = 0
    matched: set[tuple[int, int]] = set()
    for index, request in enumerate(requests):
        source_index, run_index = index % len(samples), index // len(samples)
        sample = samples[source_index]
        require(isinstance(sample, dict) and sample.get("sourceIndex") == source_index,
                "resolved source indices are not contiguous")
        sequence, when = request.get("stimulusSequence"), request.get("requestedHostMonotonicNs")
        require(sequence == index + 1 and type(sequence) is int and request.get("sourceIndex") == source_index
                and type(when) is int and when > previous_request_ns,
                "requested sample sequence or timestamp is discontinuous")
        previous_request_ns = when
        offset = request.get("replayOffsetSeconds")
        require(type(offset) in (float, int) and math.isfinite(offset)
                and type(sample.get("offsetSeconds")) in (float, int)
                and abs(offset - sample["offsetSeconds"]) <= 0.000001,
                "requested sample offset differs from resolved scenario")
        expected = request.get("expected", {})
        require(isinstance(expected, dict) and isinstance(sample.get("phase"), str)
                and expected.get("phase") == sample["phase"]
                and expected.get("muted") is sample.get("muted")
                and expected.get("displayOn") is True and expected.get("arrowBlink") is False
                and expected.get("bandBlink") is False, "requested phase/display policy differs from scenario")
        authored_alerts = sample.get("alerts")
        require(isinstance(authored_alerts, list) and all(isinstance(row, dict) for row in authored_alerts),
                "invalid authored alert table")
        fields = ("band", "bandMask", "frequencyMHz", "direction", "priority", "junk", "photoType")
        authored = [{**{key: row.get(key) for key in fields}, "bars": row.get("strength")}
                    for row in authored_alerts]
        actual_alerts = expected.get("alerts")
        require(isinstance(actual_alerts, list) and all(isinstance(row, dict) for row in actual_alerts)
                and [{key: row.get(key) for key in (*fields, "bars")} for row in actual_alerts] == authored,
                "requested alert table was filtered or changed from the authored scenario")
        notifications = request.get("notifications")
        # A V1 display laser is independent of the radar-only 0x43 table.
        table = ([row for row in authored if row["band"] != "laser"]
                 if sample.get("laserDisplayOnly") is True else authored)
        table_rows = max(1, len(table))
        require(isinstance(notifications, list) and len(notifications) == table_rows + 1,
                "complete alert table and display packet were not requested")
        table_ns = None
        for ordinal, notification in enumerate(notifications):
            require(isinstance(notification, dict) and notification.get("ordinal") == ordinal,
                    "notification ordinals are not contiguous")
            key = (sequence, ordinal)
            event = accepted.get(key)
            require(event is not None, "planned notification has no acceptance")
            try:
                payload = bytes.fromhex(notification.get("bytesHex", ""))
                received_payload = bytes.fromhex(event.get("payloadHex", ""))
            except (ValueError, TypeError) as exc:
                raise CaptureError("Replay delivery evidence has malformed packet hex") from exc
            require(len(payload) >= 7 and payload[0] == 0xAA and payload[-1] == 0xAB
                    and payload[-2] == sum(payload[:-2]) % 256, "planned packet checksum is invalid")
            require(notification.get("channel") == "display_short" and event.get("characteristic") == "B2CE"
                    and payload == received_payload and event.get("payloadSha256") == hashlib.sha256(payload).hexdigest()
                    and event["hostMonotonicNs"] >= when, "accepted bytes/channel/time differ from request")
            if ordinal < table_rows:
                require(notification.get("kind") == "alert_row" and notification.get("alertRowCount") == len(table)
                        and notification.get("alertRowIndex") == (ordinal + 1 if table else 0)
                        and payload[3] == 0x43, "accepted table row identity is incomplete")
                table_ns = event["hostMonotonicNs"]
            else:
                require(notification.get("kind") == "display_frame" and payload[3] == 0x31,
                        "accepted display frame is missing")
            matched.add(key)
        require(table_ns is not None and table_ns > previous_table_ns, "accepted alert tables are out of order")
        previous_table_ns = table_ns
        if source_index == 0 or phases[-1]["phase"] != sample["phase"]:
            if phases:
                phases[-1]["end_ns"] = table_ns
            phases.append({"phase": sample["phase"], "run_index": run_index,
                           "start_ns": table_ns, "request_start_ns": when, "last_request_ns": when,
                           "first_stimulus_sequence": sequence, "end_ns": None})
        else:
            phases[-1]["last_request_ns"] = when
    require(matched == set(accepted), "acceptance references an unknown planned emission")
    return {"scenario_sha256": digest, "completed_runs": runs, "requested_stimuli": len(requests),
            "accepted_notifications": len(matched), "phase_intervals": phases,
            "anchor_kind": "host_notification_acceptance", "notification_acceptance_is_dut_ack": False}


def terminal_clear_event(events: list[dict[str, Any]]) -> dict[str, Any] | None:
    """The player's final clear is untagged, after the last authored sample.

Scenario clears include a following display packet. They must not be used to
claim a packet-free tail while the terminal clear is still queued asynchronously.
"""
    stimuli = [event for event in events if event.get("state") == "stimulus_requested"]
    if not stimuli:
        return None
    last_request = stimuli[-1].get("requestedHostMonotonicNs")
    if type(last_request) is not int:
        raise CaptureError("last stimulus has no request timestamp")
    candidates = [event for event in events if is_clear_notification(event)
                  and event.get("stimulusSequence") is None
                  and event["hostMonotonicNs"] >= last_request]
    return candidates[-1] if candidates else None


def is_idle_notification(event: dict[str, Any], *, require_untagged: bool = True) -> bool:
    """A checksum-valid idle display; terminal callers require it untagged."""
    if (event.get("state") != "notification_accepted" or event.get("characteristic") != "B2CE"
            or (require_untagged and (event.get("stimulusSequence") is not None
                                     or event.get("emissionOrdinal") is not None))):
        return False
    try:
        raw = bytes.fromhex(event.get("payloadHex", ""))
    except (TypeError, ValueError):
        return False
    mode_bits = {0x77: 0x04, 0x18: 0x08, 0x38: 0x0C, 0x39: 0x04, 0x1C: 0x08, 0x3E: 0x04}
    return (len(raw) == 15 and raw[:5] == bytes.fromhex("AAD8EA3109")
            and raw[5] in mode_bits and raw[6] == raw[5] and raw[7:10] == bytes(3)
            and raw[10] in (0x0C, 0x0D) and raw[11] == mode_bits[raw[5]]
            and raw[12] >> 4 <= 9 and raw[12] & 0x0F <= 9
            and raw[-1] == 0xAB and raw[-2] == sum(raw[:-2]) % 256
            and type(event.get("hostMonotonicNs")) is int and event["hostMonotonicNs"] > 0)


def terminal_clear_bundle(events: list[dict[str, Any]], *, max_skew_s: float = .25
                          ) -> tuple[dict[str, Any], dict[str, Any]] | None:
    """Require the terminal table-clear then idle-display pair before silence."""
    if not math.isfinite(max_skew_s) or not 0 < max_skew_s <= .25:
        raise ValueError("terminal clear bundle allowance must be positive and at most 0.25 seconds")
    clear = terminal_clear_event(events)
    if clear is None:
        return None
    after = [event for event in events[events.index(clear) + 1:]
             if event.get("state") == "notification_accepted"]
    if not after:
        return None
    idle = after[0]
    if not is_idle_notification(idle):
        raise CaptureError("terminal count-zero was not followed by the required accepted idle display")
    skew = idle["hostMonotonicNs"] - clear["hostMonotonicNs"]
    if not 0 <= skew <= round(max_skew_s * 1e9):
        raise CaptureError("terminal clear/idle bundle exceeds the 0.25 second observation allowance")
    return clear, idle


def clearance_scenario() -> dict[str, Any]:
    # Player emits the empty table plus one idle display after the last live
    # sample, retiring both independent protocol owners. --quiet-after-complete
    # then holds the BLE connection without further packets.
    return {"band": "K", "frequencyMHz": 24150, "samples": [
        {"offsetSeconds": index / 3, "strength": 6, "direction": "FRONT", "muteState": "off"}
        for index in range(16)]}


def warning_scenario() -> dict[str, Any]:
    """The measured zero-volume encounter, followed by connected packet silence."""
    return {"band": "K", "frequencyMHz": 24150, "samples": [
        {"offsetSeconds": index / 3, "strength": 6, "direction": "FRONT", "muteState": "off"}
        for index in range(28)]}


def jbv1_scenario(*, live_seconds: int = 120) -> dict[str, Any]:
    """Bounded continuous phases advanced by the app runner's observed results.

    Numeric phase indices become generic external_N labels in replay evidence;
    no source label is imported from runtime input. Mode and volume are left to
    actual accessory commands rather than detector-authored checkpoints.
    This first round trip uses distinct Ka frequencies; other bands and their
    app policies require their own selected cases.
    """
    phases = [(False, "Ka", 34700), (True, "Ka", 34700),
              (False, "Ka", 34700), (True, "Ka", 34850),
              (False, "K", 24150), (True, "Ka", 34700),
              (False, "Ka", 34700)]
    if type(live_seconds) is not int or not 120 <= live_seconds <= 900:
        raise ValueError("JBV1 live phase requires 120..900 whole seconds")
    samples, start_tick = [], 0
    for phase, (active, band, frequency) in enumerate(phases):
        ticks = live_seconds * 3 if phase == 1 else 360
        samples.extend({"offsetSeconds": (start_tick + tick) / 3,
         "strength": 6, "direction": "FRONT", "muteState": "off",
         "active": active, "band": band, "frequencyGHz": frequency / 1000,
         "phaseIndex": phase}
        for tick in range(ticks))
        start_tick += ticks
    return {"band": "Ka", "frequencyMHz": 34700, "samples": samples}


def jbv1_timing_scenario() -> dict[str, Any]:
    """One held clear prefix, then a fixed three-pulse Ka train and clear hold.

    Only the prefix may be sought. Exact segment edges preserve500ms pulses
    while repeated notifications retain the ordinary approximately3Hz cadence.
    """
    phases = [(600., False, 34700), (.5, True, 34700), (1., False, 34700),
              (.5, True, 34750), (1., False, 34700), (.5, True, 34800), (600., False, 34700)]
    samples, start = [], 0.
    for index, (duration, active, frequency) in enumerate(phases):
        for tick in range(math.ceil(duration*3)):
            samples.append({"offsetSeconds": start+tick/3, "strength": 6, "direction": "FRONT",
                "muteState": "off", "active": active, "band": "Ka", "frequencyGHz": frequency/1000,
                "phaseIndex": index})
        start += duration
    return {"band": "Ka", "frequencyMHz": 34700, "samples": samples}


def jbv1_programming_scenario() -> dict[str, Any]:
    """Finish a short clear timeline, then retain requested empty-table/idle traffic.

    Programming completion belongs to its command/readback owner. This source
    reports only its actual finite timeline and subsequent graceful shutdown.
    """
    return {"band": "X", "frequencyMHz": 10525, "samples": [
        {"offsetSeconds": tick / 3, "strength": 0, "direction": "FRONT",
         "muteState": "off", "active": False, "phaseIndex": 0}
        for tick in range(4)]}


def accepted_capture_replies(events: list[dict[str, Any]], detector_volume: int) -> dict[str, Any] | None:
    """The paused audio lead must deliver the emulator's complete settings reply set.

    This is transport evidence, not a DUT acknowledgement. The subsequent
    maintenance capture independently requires a complete matching boot/session.
    """
    replies: dict[int, list[tuple[dict[str, Any], bytes]]] = {}
    for event in events:
        if event.get("state") != "notification_accepted" or event.get("characteristic") != "B2CE":
            continue
        try:
            raw = bytes.fromhex(event.get("payloadHex", ""))
        except (TypeError, ValueError):
            continue
        if (len(raw) >= 8 and raw[:3] == bytes.fromhex("AAD6EA") and raw[-1] == 0xAB
                and raw[4] == len(raw)-6 and raw[-2] == sum(raw[:-2]) % 256
                and type(event.get("hostMonotonicNs")) is int and event["hostMonotonicNs"] > 0):
            replies.setdefault(raw[3], []).append((event, raw[5:-2]))
    if not {0x02, 0x3D, 0x12, 0x23, 0x20, 0x17} <= replies.keys():
        return None
    version, volume, user, sections, maximum = [replies[key][-1] for key in (0x02, 0x3D, 0x12, 0x23, 0x20)]
    if (version[1] != b"v4.1038" or volume[1] != bytes([detector_volume, 0, detector_volume, 0])
            or len(user[1]) != 6 or len(sections[1]) != 10 or maximum[1] != b"\x01"):
        return None
    definitions = {raw[0] & 0x3F: event for event, raw in replies[0x17]
                   if len(raw) == 5 and raw[0] & 0xC0 == 0x80}
    if set(definitions) != {0, 1}:
        return None
    selected = [version[0], volume[0], user[0], sections[0], maximum[0], *definitions.values()]
    return {"accepted_reply_sequences": [event["globalTxSequence"] for event in selected],
            "latest_accepted_ns": max(event["hostMonotonicNs"] for event in selected),
            "notification_acceptance_is_dut_ack": False}


class ReplaySession:
    """One owned emulator, with bounded cleanup and optional same-link restart."""

    def __init__(self, executable: Path, out_dir: Path, scenario: str = "clearance", *,
                 authored: dict[str, Any] | None = None, detector_volume: int = 4,
                 event_callback: Callable[[dict[str, Any]], None] | None = None,
                 lease_factory: Callable[..., Any] = V1RadioLease,
                 process_factory: Callable[..., Any] = subprocess.Popen,
                 clock: Callable[[], float] = time.monotonic,
                 sleep: Callable[[float], None] = time.sleep):
        if scenario not in {"clearance", "persistence", *AUTHORED_REPLAY_SCENARIOS}:
            raise ValueError("unknown behavior replay scenario")
        if ((scenario in AUTHORED_REPLAY_SCENARIOS) != (authored is not None)
                or type(detector_volume) is not int or not 0 <= detector_volume <= 9):
            raise ValueError("authored replay requires input and valid detector volume")
        self.executable, self.out_dir = Path(executable).resolve(), Path(out_dir).resolve()
        if any((ancestor / ".git").exists() for ancestor in (self.out_dir, *self.out_dir.parents)):
            raise ValueError("behavior replay evidence must be outside Git checkouts")
        self.out_dir.mkdir(parents=True, mode=0o700, exist_ok=False)
        self.scenario, self.event_callback = scenario, event_callback
        self.authored, self.detector_volume = authored, detector_volume
        self._released = False
        self.lease_factory, self.process_factory = lease_factory, process_factory
        self.clock, self.sleep = clock, sleep
        self.lease = self.process = self.log_handle = None
        self.master_fd: int | None = None
        self.events: list[dict[str, Any]] = []
        self.control_requests: list[dict[str, Any]] = []
        self.fixture_recovery_requests: list[dict[str, Any]] = []
        self._offset, self._pending = 0, b""
        self._completion_target = 1
        self.result: dict[str, Any] | None = None
        self.log_path = self.out_dir / "v1replay.log"

    def start(self) -> None:
        if self.process is not None or self.result is not None:
            raise CaptureError("replay session cannot be started twice")
        if not self.executable.is_file() or not os.access(self.executable, os.X_OK):
            raise CaptureError("v1replay executable is missing or not executable")
        self.lease = self.lease_factory()
        self.lease.__enter__()
        slave_fd = None
        try:
            self.log_handle = self.log_path.open("xb")
            command = [str(self.executable), "bench", "--machine-events",
                       "--blink-profile", "steady", "--owner-pid", str(os.getpid()),
                       "--state-file", str(self.out_dir / "detector-state.json"),
                       "--scenario-evidence", str(self.out_dir / "replay_scenario.json")]
            if self.scenario != "jbv1-programming":
                command += ["--quiet-after-complete"]
            if self.scenario == "clearance":
                path = self.out_dir / "clearance-input.json"
                _write_json(path, clearance_scenario())
                command += ["--scenario", str(path)]
            elif self.scenario == "persistence":
                command += ["--persistence-coverage"]
            else:
                path = self.out_dir / (self.scenario + "-input.json")
                _write_json(path, self.authored)
                command += ["--scenario", str(path), "--paused", "--idle-lead", "3",
                            "--volume", f"{self.detector_volume},0"]
                if self.scenario in {"jbv1", "jbv1-timing", "jbv1-programming"}:
                    command += ["--hide-after-subscribe"]
            _write_json(self.out_dir / "launch-intent.json", {
                "command": command, "executable_sha256": hashlib.sha256(self.executable.read_bytes()).hexdigest(),
                "host_monotonic_ns": round(self.clock() * 1e9)})
            self.master_fd, slave_fd = pty.openpty()
            self.process = self.process_factory(command, cwd=self.executable.parent.parent,
                stdin=slave_fd, stdout=self.log_handle, stderr=subprocess.STDOUT,
                start_new_session=True, pass_fds=(self.lease.fd,))
        except BaseException:
            self.finish(False)
            raise
        finally:
            if slave_fd is not None:
                os.close(slave_fd)

    def poll(self, *, final: bool = False) -> list[dict[str, Any]]:
        if self.log_path.exists():
            with self.log_path.open("rb") as log:
                log.seek(self._offset)
                chunk = log.read()
                self._offset += len(chunk)
            self._pending += chunk
        lines = self._pending.split(b"\n")
        self._pending = lines.pop()
        if final and self._pending:
            lines.append(self._pending)
            self._pending = b""
        for line in lines:
            prefix = b"V1REPLAY_EVENT "
            if prefix not in line:
                continue
            try:
                event = json.loads(line.split(prefix, 1)[1])
            except (UnicodeDecodeError, json.JSONDecodeError) as exc:
                raise CaptureError("replay emitted malformed machine evidence") from exc
            if not isinstance(event, dict) or not isinstance(event.get("state"), str):
                raise CaptureError("replay machine evidence has no state")
            event["observerHostMonotonicNs"] = round(self.clock() * 1e9)
            self.events.append(event)
            if self.event_callback:
                self.event_callback(dict(event))
        return list(self.events)

    def health_problem(self) -> str:
        self.poll()
        if self.process is None:
            return "replay did not start"
        code = self.process.poll()
        return "" if code is None else f"replay exited early with code {code}"

    def wait_complete(self, timeout_s: float = 150, *, pump: Callable[[], None] | None = None) -> dict[str, Any]:
        if not math.isfinite(timeout_s) or timeout_s <= 0:
            raise ValueError("replay timeout must be positive")
        deadline = self.clock() + timeout_s
        while self.clock() < deadline:
            if pump:
                pump()
            problem = self.health_problem()
            if problem:
                raise CaptureError(problem)
            complete = [event for event in self.events if event["state"] == "complete"]
            if len(complete) >= self._completion_target:
                return complete[self._completion_target - 1]
            self.sleep(.05)
        raise CaptureError("replay did not complete before its deadline")

    def paused_ready(self) -> bool:
        """Require the active subscription, real START and accepted idle controls."""
        return self._paused_blocker() is None

    def _paused_blocker(self) -> str | None:
        if self.scenario not in AUTHORED_REPLAY_SCENARIOS or self._released:
            raise CaptureError("readiness requires the owned unreleased authored replay")
        problem = self.health_problem()
        if problem:
            raise CaptureError(problem)
        if any(event["state"] == "stimulus_requested" for event in self.events):
            raise CaptureError("authored stimulus began before automatic release")
        transports = [event for event in self.events if event["state"] == "session_transport"]
        log = self.log_path.read_text(errors="replace")
        if not transports or transports[-1].get("active") is not True:
            if any(e["state"] == "advertising_state" and e.get("advertising") is True for e in self.events):
                return "advertising observed, no active display subscription"
            if "Bluetooth is not powered on for this process" in log:
                return "replay reported Bluetooth unavailable, no advertising observed"
            return "no active display subscription"
        if "reqStartAlertData — alert table enabled" not in log:
            return "display subscribed, START missing"
        if "paused" not in log:
            return "replay pause missing"
        if not any(is_idle_notification(event) for event in self.events):
            return "accepted idle notification missing"
        if accepted_capture_replies(self.events, self.detector_volume) is None:
            return "required control replies missing"
        return None

    def release_after_idle(self, seconds: float = 3, *, timeout_s: float = 120,
                           pump: Callable[[], None] | None = None) -> dict[str, Any]:
        """Automatically release once a continuous connected idle is observed."""
        if not math.isfinite(seconds) or seconds < 3 or not math.isfinite(timeout_s) or timeout_s <= 0:
            raise ValueError("readiness requires at least three idle seconds and a bounded timeout")
        deadline = self.clock() + timeout_s
        blocker = "no handshake observation"
        while self.clock() < deadline:
            if pump:
                pump()
            blocker = self._paused_blocker()
            if blocker is None:
                break
            self.sleep(.05)
        else:
            raise CaptureError(f"authored replay did not reach paused handshake readiness: {blocker}")
        ready = round(self.clock() * 1e9)
        capture_replies = accepted_capture_replies(self.events, self.detector_volume)
        event_index = len(self.events)
        while self.clock() < ready / 1e9 + seconds:
            if pump:
                pump()
            if not self.paused_ready() or any(event.get("state") == "session_transport"
                    and event.get("active") is False for event in self.events[event_index:]):
                raise CaptureError("connected-idle control lost transport")
            self.sleep(.05)
        if pump:
            pump()
        if not self.paused_ready() or any(event.get("state") == "session_transport"
                and event.get("active") is False for event in self.events[event_index:]):
            raise CaptureError("connected-idle control lost transport")
        if self.master_fd is None:
            raise CaptureError("authored replay has no owned input channel")
        before = round(self.clock() * 1e9)
        if self.scenario == "warning":
            zero = [event["hostMonotonicNs"] for event in self.events if is_idle_notification(event)
                    and bytes.fromhex(event["payloadHex"])[12] == 0]
            if seconds < 7 or not zero or before >= min(zero) + 14_000_000_000:
                raise CaptureError("warning replay could not release within its pre-warning idle window")
        os.write(self.master_fd, b" ")
        self._released = True
        return {"idle_started_ns": ready, "release_before_ns": before,
                "release_after_ns": round(self.clock() * 1e9),
                "capture_replies": capture_replies,
                "readiness": "accepted idle display and complete capture replies, active transport, parsed START log, paused timeline"}

    def next_change(self) -> dict[str, Any]:
        """Request one JBV1 phase transition; callers must observe its delivery.

        The write bracket records host input only. A later stimulus request and
        matching accepted notifications establish which transition occurred.
        """
        if self.scenario not in {"jbv1", "jbv1-timing"} or not self._released or self.master_fd is None:
            raise CaptureError("phase control requires the released owned JBV1 replay")
        problem = self.health_problem()
        if problem:
            raise CaptureError(problem)
        transports = [event for event in self.events if event.get("state") == "session_transport"]
        stimuli = [event for event in self.events if event.get("state") == "stimulus_requested"]
        if not transports or transports[-1].get("active") is not True or not stimuli:
            raise CaptureError("phase control has no current transport/stimulus evidence")
        last = stimuli[-1]
        phase = last.get("expected", {}).get("phase")
        expected_current = f"external_{len(self.control_requests)}"
        controls = 1 if self.scenario == "jbv1-timing" else 6
        if phase != expected_current or len(self.control_requests) >= controls:
            raise CaptureError("previous JBV1 phase transition is unobserved or timeline advanced unexpectedly")
        record = {"control": "next_change", "control_sequence": len(self.control_requests) + 1,
                  "from_phase": phase, "expected_phase": f"external_{len(self.control_requests) + 1}",
                  "after_event_index": len(self.events), "after_stimulus_sequence": last.get("stimulusSequence"),
                  "request_before_ns": round(self.clock() * 1e9)}
        count = os.write(self.master_fd, b".")
        record["request_after_ns"] = round(self.clock() * 1e9)
        if count != 1:
            raise CaptureError("JBV1 phase-control input was not written completely")
        self.control_requests.append(record)
        return dict(record)

    def reset_fixture_soft_mute(self) -> dict[str, Any]:
        """Write the owned fixture's mute reset once; never an app ESP command.

        The caller must already prove that its accepted app mute owns this
        fixture state. Only later source feedback and fresh app observations
        establish restoration. This operation cannot qualify policy unmute.
        """
        if (self.scenario != "jbv1" or not self._released or self.master_fd is None
                or self.result is not None):
            raise CaptureError("fixture recovery requires the released owned JBV1 replay")
        if self.fixture_recovery_requests:
            raise CaptureError("fixture mute recovery was already attempted; it cannot be retried")
        problem = self.health_problem()
        if problem:
            raise CaptureError(problem)
        transports = [event for event in self.events if event.get("state") == "session_transport"]
        stimuli = [event for event in self.events if event.get("state") == "stimulus_requested"]
        samples = self.authored.get("samples", []) if isinstance(self.authored, dict) else []
        if (not transports or transports[-1].get("active") is not True or not stimuli
                or not samples or any(sample.get("muteState") != "off" for sample in samples)):
            raise CaptureError("fixture mute recovery has no active authored-unmuted source")
        last = stimuli[-1]
        expected = last.get("expected")
        if (not isinstance(expected, dict) or expected.get("muted") is not True
                or expected.get("phase") not in {"external_1", "external_2", "external_3"}):
            raise CaptureError("fixture mute recovery requires a currently muted supported phase")
        before = round(self.clock() * 1e9)
        when, sequence = last.get("requestedHostMonotonicNs"), last.get("stimulusSequence")
        if (type(when) is not int or not 0 < when <= before
                or type(sequence) is not int or sequence <= 0):
            raise CaptureError("fixture mute recovery source has invalid request identity/time")
        intent_path = self.out_dir / "fixture-soft-mute-recovery-intent.json"
        receipt_path = self.out_dir / "fixture-soft-mute-recovery-receipt.json"
        if intent_path.exists() or receipt_path.exists():
            raise CaptureError("fixture mute recovery has an existing intent; input cannot be repeated")
        record = {"control": "reset_fixture_soft_mute", "scope": "recovery_only_not_app_command",
                  "fixture_recovery_sequence": 1, "source_phase": expected["phase"],
                  "source_stimulus": json.loads(json.dumps(last, allow_nan=False)),
                  "after_event_index": len(self.events), "before_event_count": len(self.events),
                  "after_stimulus_sequence": sequence, "request_before_ns": before,
                  "write_attempts": 0, "bytes_written": None, "transport_outcome": "not_dispatched",
                  "app_command_emitted": False, "intent_path": str(intent_path), "receipt_path": str(receipt_path)}
        # An exclusive, durable intent precedes any write. Its existence also
        # blocks a new owner from accidentally replaying an uncertain toggle.
        try:
            with intent_path.open("x", encoding="utf-8") as handle:
                json.dump(record, handle, indent=2, sort_keys=True, allow_nan=False)
                handle.write("\n")
                handle.flush()
                os.fsync(handle.fileno())
            directory_fd = os.open(self.out_dir, os.O_RDONLY)
            try:
                os.fsync(directory_fd)
            finally:
                os.close(directory_fd)
        except OSError as exc:
            raise CaptureError("fixture recovery intent could not be durably recorded; no input dispatched") from exc
        self.fixture_recovery_requests.append(record)
        record["write_attempts"] = 1
        record["transport_outcome"] = "uncertain"
        failure = None
        try:
            record["bytes_written"] = os.write(self.master_fd, b"m")
            if record["bytes_written"] != 1:
                raise CaptureError("fixture mute recovery input was not written completely")
            record["transport_outcome"] = "command_written"
        except Exception as exc:
            failure = exc
        finally:
            record["request_after_ns"] = round(self.clock() * 1e9)
            record["after_event_count"] = len(self.events)
            try:
                _write_json(receipt_path, record)
            except Exception as exc:
                failure = failure or exc
        if failure is not None:
            error = CaptureError("fixture mute recovery is uncertain; input must not be repeated")
            error.fixture_recovery_receipt = json.loads(json.dumps(record))
            raise error from failure
        return json.loads(json.dumps(record))

    def _jbv1_controlled_completion(self, phases: list[dict[str, Any]]) -> bool:
        if ([phase["phase"] for phase in phases] != [f"external_{index}" for index in range(7)]
                or [request["expected_phase"] for request in self.control_requests]
                    != [f"external_{index}" for index in range(1, 7)]):
            return False
        return self._jbv1_final_bundle()

    def _jbv1_timing_completion(self, phases: list[dict[str, Any]]) -> bool:
        final = [event.get("requestedHostMonotonicNs") for event in self.events
                 if event.get("state") == "stimulus_requested"
                 and event.get("expected", {}).get("phase") == "external_6"]
        return bool([phase["phase"] for phase in phases] == [f"external_{index}" for index in range(7)]
            and [request["expected_phase"] for request in self.control_requests] == ["external_1"]
            and len(final) >= 2 and all(type(when) is int for when in final)
            and final[-1]-final[0] >= 2_000_000_000 and self._jbv1_final_bundle())

    def _jbv1_final_bundle(self) -> bool:
        final = [event for event in self.events if event.get("state") == "stimulus_requested"
                 and event.get("expected", {}).get("phase") == "external_6"
                 and event.get("expected", {}).get("alerts") == []]
        for request in final:
            accepted = [event for event in self.events
                        if event.get("state") == "notification_accepted"
                        and event.get("stimulusSequence") == request.get("stimulusSequence")]
            clear = [event for event in accepted if event.get("emissionOrdinal") == 0
                     and is_clear_notification(event)]
            idle = [event for event in accepted if event.get("emissionOrdinal") == 1
                    and is_idle_notification(event, require_untagged=False)]
            if (len(clear) == len(idle) == 1
                    and type(request.get("requestedHostMonotonicNs")) is int
                    and request["requestedHostMonotonicNs"] <= clear[0]["hostMonotonicNs"]
                    <= idle[0]["hostMonotonicNs"]):
                return True
        return False

    def hold_quiet(self, seconds: float = 6, *, pump: Callable[[], None] | None = None,
                   delivery_timeout_s: float = 2) -> dict[str, Any]:
        if not math.isfinite(seconds) or seconds <= 0:
            raise ValueError("quiet observation duration must be positive")
        if not math.isfinite(delivery_timeout_s) or delivery_timeout_s <= 0:
            raise ValueError("terminal delivery timeout must be positive")
        self.poll()
        if sum(event["state"] == "complete" for event in self.events) < self._completion_target:
            raise CaptureError("quiet observation requires completed playback")
        delivery_deadline = self.clock() + delivery_timeout_s
        bundle = terminal_clear_bundle(self.events)
        while bundle is None and self.clock() < delivery_deadline:
            if pump:
                pump()
            problem = self.health_problem()
            if problem:
                raise CaptureError(problem)
            bundle = terminal_clear_bundle(self.events)
            if bundle is None:
                self.sleep(.05)
        if bundle is None:
            raise CaptureError("no complete accepted terminal count-zero/idle-display bundle was observed")
        anchor, idle = bundle
        transports = [event for event in self.events if event.get("state") == "session_transport"]
        if not transports or transports[-1].get("active") is not True:
            raise CaptureError("quiet observation has no active transport evidence")
        started = self.clock()
        # Persistence belongs to the count-zero; silence begins only once the
        # following idle packet has retired the independently owned LED display.
        deadline = max(started, idle["hostMonotonicNs"] / 1e9) + seconds
        while self.clock() < deadline:
            if pump:
                pump()
            problem = self.health_problem()
            if problem:
                raise CaptureError(problem)
            self.sleep(.05)
        # Include traffic arriving during the final bounded sleep before
        # certifying the observation endpoint.
        problem = self.health_problem()
        if problem:
            raise CaptureError(problem)
        following = [event for event in self.events[self.events.index(idle) + 1:]
                     if event.get("state") == "notification_accepted"]
        anchor_index = self.events.index(anchor)
        transport_losses = [event for event in self.events[anchor_index + 1:]
                            if event.get("state") == "session_transport" and event.get("active") is False]
        if following or transport_losses:
            raise CaptureError("quiet connected tail had later traffic or lost transport")
        return {"clear_accepted_ns": anchor["hostMonotonicNs"],
                "clear_global_tx_sequence": anchor.get("globalTxSequence"),
                "idle_accepted_ns": idle["hostMonotonicNs"],
                "idle_global_tx_sequence": idle.get("globalTxSequence"),
                "quiet_started_ns": idle["hostMonotonicNs"],
                "clear_bundle_skew_ns": idle["hostMonotonicNs"] - anchor["hostMonotonicNs"],
                "max_clear_bundle_skew_s": .25,
                "observed_until_ns": round(self.clock() * 1e9),
                "anchor_kind": "host_notification_acceptance", "later_accepted_notifications": 0}

    def restart(self) -> None:
        self.poll()
        if self.master_fd is None or sum(event["state"] == "complete" for event in self.events) < self._completion_target:
            raise CaptureError("restart requires the owned completed replay")
        if self.health_problem():
            raise CaptureError("cannot restart an exited replay")
        self._completion_target += 1
        os.write(self.master_fd, b"r")

    def finish(self, completed: bool) -> dict[str, Any]:
        if self.result is not None:
            return self.result
        errors = []
        was_running = self.process is not None and self.process.poll() is None
        try:
            if was_running:
                self.process.send_signal(signal.SIGTERM)
                try:
                    self.process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    os.killpg(self.process.pid, signal.SIGKILL)
                    self.process.wait(timeout=2)
            if self.log_handle:
                self.log_handle.close()
            self.poll(final=True)
        except Exception as exc:
            errors.append(str(exc))
        finally:
            if self.log_handle and not self.log_handle.closed:
                self.log_handle.close()
            if self.master_fd is not None:
                os.close(self.master_fd)
                self.master_fd = None
            if self.lease:
                self.lease.__exit__(None, None, None)
                self.lease = None
        code = self.process.poll() if self.process else None
        graceful = bool(self.events and self.events[-1]["state"] == "stopped" and code == 0)
        complete_count = sum(event["state"] == "complete" for event in self.events)
        try:
            phases = phase_intervals(self.events)
        except CaptureError as exc:
            errors.append(str(exc))
            phases = []
        authored_complete = complete_count >= self._completion_target
        controlled_complete = self.scenario == "jbv1" and self._jbv1_controlled_completion(phases)
        train_complete = self.scenario == "jbv1-timing" and self._jbv1_timing_completion(phases)
        collection_complete = (controlled_complete if self.scenario == "jbv1" else
                               train_complete if self.scenario == "jbv1-timing" else authored_complete)
        self.result = {"scenario": self.scenario, "lifecycle_completed": bool(
            completed and was_running and graceful and collection_complete and not errors),
            "completion_kind": ("controlled_phases" if self.scenario == "jbv1" else
                                "fixed_train" if self.scenario == "jbv1-timing" else "authored_timeline"),
            "authored_timeline_completed": authored_complete,
            "controlled_phases_completed": controlled_complete,
            "fixed_train_completed": train_complete,
            "control_requests": self.control_requests,
            "fixture_recovery_requests": self.fixture_recovery_requests,
            "returncode": code, "graceful_stop_confirmed": graceful, "errors": errors,
            "complete_count": complete_count, "events": self.events,
            "accepted_clear_events": [event for event in self.events if is_clear_notification(event)],
            "phase_intervals": phases, "notification_acceptance_is_dut_ack": False}
        _write_json(self.out_dir / "behavior_replay_result.json", self.result)
        return self.result
