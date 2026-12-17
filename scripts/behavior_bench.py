#!/usr/bin/env python3
"""Unattended, preserving behavior qualification on installed firmware.

No flash, factory reset, credential change or detector Apply is performed.
Run artifacts must be private and outside every Git checkout. Use `restore`
after a host interruption; `analyze` reads a finished capture without a DUT.
"""
from __future__ import annotations

import argparse
from bisect import bisect_left, bisect_right
from contextlib import nullcontext
from contextvars import copy_context
from copy import deepcopy
import fcntl
import hashlib
import importlib.metadata
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import signal
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts/bench"))
import usb_profiles as usb
from behavior_browser import BrowserDriver, canonical_display
from behavior_capture import (CaptureError, CaptureSession, ReplaySession, RecordedFrames, verified_replay_delivery,
                              warning_scenario, accepted_capture_replies, terminal_clear_bundle, is_idle_notification)
from behavior_state import (BehaviorFailure, DeviceHttpError, DeviceTransportError, HttpDevice, Incomplete, RecoveryJournal,
                            atomic_json, differences, digest, result_status, semantic_snapshot as semantic_snapshot, verify_identity)
from behavior_visual import (observe_frame, evaluate_palette, evaluate_clearance,
                             evaluate_card_clearance, evaluate_takeover)
from run_window import DutLease as ManagedDutLease, try_join_maintenance_wifi, MaintenanceAssociation

SENTINELS = {"red": 0xF800, "green": 0x07E0, "blue": 0x001F,
             "cyan": 0x07FF, "magenta": 0xF81F, "yellow": 0xFFE0}
BARS_A = ["red", "green", "blue", "cyan", "magenta", "yellow"]
BARS_B = ["yellow", "red", "green", "blue", "cyan", "magenta"]
PREVIEW_SECONDS = 39.0  # Stop before the muted step at 42 seconds.
DEFAULT_BASE_URL = "http://192.168.35.5"
DEFAULT_SSID = "V1-Simple"
VISUAL_SUITES = ("all", "colors", "clearance", "acceptance")
AUDIO_SUITES = ("audio", "k-volume", "acceptance")
JBV1_SUITES = ("jbv1", "jbv1-timing", "jbv1-settings", "jbv1-controls", "jbv1-soft-mute", "jbv1-programming", "jbv1-sweeps", "jbv1-profiles", "jbv1-quiet-handoff", "jbv1-background", "jbv1-alerts", "jbv1-live-interruption", "jbv1-sweep-writes", "jbv1-dut-reset", "jbv1-multiple-alerts", "jbv1-dark-display")
REPLAY_SUITES = {"all", "clearance", "warning", "laser-count", *JBV1_SUITES, *AUDIO_SUITES} - {"jbv1-settings"}
WARNING_CHECKS = ("warning_idle_controls", "warning_onset", "warning_blink", "warning_expiry")
MAINTENANCE_JOIN_SECONDS = 120
MAINTENANCE_FAST_PROBE_SECONDS = .5
IDLE_CAMERA_RECIPE_SUITES = frozenset(("acceptance", "warning", "jbv1", "jbv1-dut-reset",
                                      "jbv1-multiple-alerts", "jbv1-dark-display"))
RECIPE_CAMERA_POLICY = "on_recipe_normal_boot_v1"
PROFILE_CAMERA_POLICY = "on_profile_retention_boot_v1"
TEMPORARY_PROFILE = "bench-test"


def camera_failure_detail(receipt):
    return "; ".join(receipt.get("errors") or ()) or "Camera evidence did not finalize successfully"


def failed_camera_released(directory, receipt):
    """Require a recorder exit or an explicit, uncontradicted failure before launch."""
    if (not isinstance(receipt, dict) or receipt.get("result") != "CAPTURE_FAILED"
            or receipt.get("collection_completed") is not False):
        return False
    try:
        native_path = directory / "camera_result.json"
        if native_path.is_symlink() or not native_path.is_file():
            return False
        native = json.loads(native_path.read_bytes())
        if not isinstance(native, dict) or digest({"collection_completed": False, **native}) != digest(receipt):
            return False
        attempted = receipt.get("recorder_launch_attempted", True)
        if attempted is not False:
            return attempted is True and type(receipt.get("recorder_returncode")) is int
        if ("recorder_returncode" not in receipt or receipt["recorder_returncode"] is not None
                or receipt.get("recorder_session") != {} or receipt.get("first_frame_event") != {}
                or receipt.get("recorder_stats") or receipt.get("recorder_failure")):
            return False
        for path in directory.iterdir():
            if (path.is_symlink() or path.name.startswith(".camera_") or path.suffix in (".mov", ".jpg")
                    or path.name in ("raw_frames", "frame_timing.ndjson", "preflight_frame_timing.ndjson")
                    or (path.name == "behavior_markers.ndjson" and path.stat().st_size)):
                return False
    except (OSError, TypeError, ValueError):
        return False
    return True


def recoverable_readback(error):
    if isinstance(error, DeviceTransportError):
        return (error.receipt["method"] == "GET" and not error.receipt.get("receipt_recording_failed")
                and error.receipt["outcome"] in {
                    "stalled", "slow_progress", "short_response", "malformed_json", "transport_error"})
    return isinstance(error, (TimeoutError, json.JSONDecodeError))


class MaintenanceReadbackInterrupted(Incomplete):
    """USB confirmed the transition, but the read-only HTTP probe failed."""
    def __init__(self, status, error):
        self.status = status
        super().__init__(f"Maintenance website could not be reached and verified on the selected USB device: {error}")


def required_checks(suite: str, *, profile_option="laser") -> set[str]:
    checks = set()
    if suite in ("all", "colors", "acceptance"):
        checks.update(name + suffix for name in ("custom_a", "custom_b", "band_colors")
                      for suffix in ("_saved", "_rebooted"))
    if suite in ("all", "clearance", "acceptance"):
        checks.update(f"persistence-{persist}_secondary" for persist in (0, 3))
        checks.add("persistence-3_fresh_takeover")
        checks.update(f"clearance-{persist}_primary_{index}" for persist in (0, 3) for index in (0, 1))
    if suite in ("profiles", "acceptance"):
        checks.update("profiles_" + action for action in ("create", "edit", "collision", "retention", "delete"))
    if suite == "warning":
        checks.update(WARNING_CHECKS)
    if suite == "jbv1":
        from jbv1 import CHECKS
        checks.update(CHECKS)
    if suite == "jbv1-quiet-handoff":
        from jbv1_quiet import CHECKS
        checks.update(CHECKS)
    if suite == "jbv1-background":
        from jbv1_background import CHECKS
        checks.update(CHECKS)
    if suite == "jbv1-alerts":
        from jbv1_alerts import CHECKS
        checks.update(CHECKS)
    if suite == "jbv1-live-interruption":
        from jbv1_live_interruption import CHECKS
        checks.update(CHECKS)
    if suite == "jbv1-dark-display":
        from jbv1_dark_display import CHECKS
        checks.update(CHECKS)
    if suite == "jbv1-dut-reset":
        from jbv1_dut_reset import CHECKS
        checks.update(CHECKS)
    if suite == "jbv1-multiple-alerts":
        from jbv1_multiple_alerts import CHECKS
        checks.update(CHECKS)
    if suite == "jbv1-timing":
        from jbv1 import TIMING_CHECKS
        checks.update(TIMING_CHECKS)
    if suite == "jbv1-settings":
        checks.update(("jbv1_preferences", "jbv1_settings_restoration", "jbv1_android_restoration"))
    if suite == "jbv1-programming":
        from jbv1_programming import CHECKS
        checks.update(CHECKS)
    if suite == "jbv1-profiles":
        from jbv1_profiles import profile_checks
        from jbv1_profile_options import select_option
        checks.update(profile_checks(select_option(profile_option)))
    if suite == "jbv1-sweep-writes":
        from jbv1_sweep_write_recipe import CHECKS
        checks.update(CHECKS)
    if suite == "jbv1-sweeps":
        from jbv1_sweeps import CHECKS
        checks.update(CHECKS)
    if suite == "jbv1-controls":
        from jbv1 import CONTROL_CHECKS
        checks.update(CONTROL_CHECKS)
    if suite == "jbv1-soft-mute":
        from jbv1 import SOFT_MUTE_CHECKS
        checks.update(SOFT_MUTE_CHECKS)
    return checks


def selected_required_checks(args) -> set[str]:
    """Keep the default one-argument recipe seam; select extra profile options explicitly."""
    option = getattr(args, "jbv1_profile_option", "laser")
    if args.suite == "jbv1-profiles" and option != "laser":
        return required_checks(args.suite, profile_option=option)
    return required_checks(args.suite)


class DutLease(ManagedDutLease):
    def __enter__(self):
        try:
            return super().__enter__()
        except RuntimeError as exc:
            raise Incomplete("Managed DUT lease unavailable: " + str(exc)) from exc


def qualify_candidate(args, directory: Path) -> dict:
    """Bind the retained CI-qualified product separately from the running host tools."""
    if getattr(args, "release_package", None):
        from jbv1_release import read_package
        package = Path(args.release_package).resolve()
        candidate = read_package(package)
        if not candidate["source_sha"].startswith(args.git) or candidate["image"] != args.image:
            raise Incomplete("Qualified release package differs from the selected DUT identity")
        path = package / "qualification.json"
    else:
        path = (Path(args.candidate_manifest) if args.candidate_manifest else
                Path(args.firmware).parent / "identity.json").expanduser().resolve()
        if args.firmware and Path(args.firmware).expanduser().resolve() != path.parent / "firmware.bin":
            raise Incomplete("Selected firmware is not the retained candidate manifest application")
        candidate = json.loads(path.read_text())
        head = candidate.get("head", "")
        if (not re.fullmatch(r"[0-9a-f]{40}", head) or not head.startswith(args.git)
                or candidate.get("ci_result") != "PASS" or candidate.get("ci_exit") != 0
                or (ROOT / ".artifacts/ci-gate-passed.sha").read_text().strip() != head):
            raise Incomplete("Candidate must have the matching successful exact-commit CI receipt")
        files = candidate.get("files", {})
        if not {"firmware.bin", "firmware.elf"} <= files.keys():
            raise Incomplete("Candidate receipt lacks the application and ELF")
        for name, expected in files.items():
            if (Path(name).name != name or name in (".", "..")
                    or not isinstance(expected, str) or not re.fullmatch(r"[0-9a-f]{64}", expected)
                    or hashlib.sha256((path.parent / name).read_bytes()).hexdigest() != expected):
                raise Incomplete("Candidate artifact identity mismatch")
        image = candidate.get("image")
        firmware = (path.parent / "firmware.bin").read_bytes()
        if (image != files["firmware.elf"] or not image.startswith(args.image)
                or len(firmware) < 208 or firmware[0] != 0xE9
                or firmware[176:208].hex() != image):
            raise Incomplete("Application descriptor, ELF and installed image identity disagree")
    host_head = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
    host_dirty = bool(subprocess.check_output(["git", "status", "--porcelain"], cwd=ROOT).strip())
    # Include lazy imports and the shipping adapters used to form expectations,
    # not only the Python modules already imported at admission time.
    tools = [item for folder, suffixes in (("scripts", {".py", ".sh", ".swift", ".txt"}),
                                            ("interface/src", {".js", ".ts", ".svelte"}),
                                            ("tools/v1replay/Sources", {".swift"}),
                                            ("tools/android-observer", {".java", ".xml", ".py"}),
                                            ("tools/freq_audio/mulaw", {".mul"}))
             for item in (ROOT / folder).rglob("*") if item.is_file() and item.suffix in suffixes]
    for relative in ("tools/v1replay/Package.swift", "interface/package-lock.json", "behavior-bench.sh",
                     "include/FreeSansBold24pt7b.h"):
        if (ROOT / relative).is_file():
            tools.append(ROOT / relative)
    receipt = {"result": "PASS", "candidate": candidate, "manifest_sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
               "host_head": host_head, "host_worktree_dirty": host_dirty,
               "host_files": {str(item.relative_to(ROOT)): hashlib.sha256(item.read_bytes()).hexdigest() for item in sorted(tools)}}
    receipt["python"] = {"version": sys.version, "executable_sha256": hashlib.sha256(Path(sys.executable).read_bytes()).hexdigest(),
                         "distributions": {item.metadata["Name"]: {"version": item.version,
                             "record_sha256": hashlib.sha256((item.read_text("RECORD") or "").encode()).hexdigest()}
                                           for item in importlib.metadata.distributions()
                                           if item.metadata.get("Name")}}
    receipt["host_executables"] = {name: hashlib.sha256(Path(path).read_bytes()).hexdigest()
                                   for name in ("node", "ffmpeg", "ffprobe", "swift")
                                   if (path := shutil.which(name)) is not None}
    replay = Path(getattr(args, "replay_executable", ROOT / "tools/v1replay/.build/v1replay"))
    if replay.is_file():
        receipt["replay_executable_sha256"] = hashlib.sha256(replay.read_bytes()).hexdigest()
    atomic_json(directory / "candidate-admission.json", receipt)
    return receipt


def progress(message: str) -> None:
    print("[behavior] " + message, flush=True)


def private_output(raw: str, *, existing: bool = False) -> Path:
    path = Path(raw).expanduser().absolute()
    if path.resolve() != path:
        raise Incomplete("Output path must not contain symlinks")
    if any((parent / ".git").exists() for parent in (path, *path.parents)):
        raise Incomplete("Output must be outside Git checkouts; it contains private settings")
    if existing:
        if not path.is_dir():
            raise Incomplete("Existing run directory is required")
    else:
        path.mkdir(parents=True, exist_ok=False, mode=0o700)
    os.chmod(path, 0o700)
    return path


def require_space(path: Path, minimum_bytes: int) -> None:
    if shutil.disk_usage(path).free < minimum_bytes:
        raise Incomplete(f"Insufficient recording space; need {minimum_bytes // 1_000_000_000} GB free")


def trial_patch(color: str, bars: list[str], *, band_mode: bool = False) -> dict:
    return {"brightness": 200, "freqUseBandColor": band_mode,
            "freq": SENTINELS[color], "bandX": SENTINELS["red"],
            "bandK": SENTINELS["green"], "bandKa": SENTINELS["blue"],
            "hideBatteryIcon": False, "hideProfileIndicator": False, "hideBleIcon": False,
            **{f"bar{index}": SENTINELS[value] for index, value in enumerate(bars, 1)}}


class LoggedLink(usb.SerialLink):
    """Exactly one serial owner; retain unsolicited boot/alert logs as well."""
    def __init__(self, port, output: Path, identity=None):
        super().__init__(port)
        self.identity = tuple(identity) if identity is not None else None
        self.log = output.open("xb")

    def read(self, count):
        raw = self.read_available(count) if getattr(self, "responsive_reads", False) else super().read(count)
        if raw:
            self.log.write(json.dumps({"host_monotonic_ns": time.monotonic_ns(),
                                      "bytes_hex": raw.hex()}).encode() + b"\n")
            self.log.flush()
        return raw

    def finish(self):
        self.close()
        self.log.close()


class IdleCameraAdmission:
    """An explicit pending registration, without a recorder or optical claims."""

    def __init__(self, directory):
        self.directory = Path(directory)
        self.released = False

    def mark(self, *args, **kwargs):
        raise Incomplete("Camera evidence cannot be marked before idle registration")

    def health_problem(self):
        raise Incomplete("Camera health cannot be inferred before idle registration")

    def release(self, completed, *, after_recording=None):
        if completed:
            raise Incomplete("A completed camera case lacks its idle registration")
        if not self.released:
            self.released = True
            if after_recording is not None:
                after_recording()

    def finalize(self):
        if not self.released:
            raise Incomplete("Pending camera admission has not been closed")
        return {"result": "INCOMPLETE", "collection_completed": False,
                "reason": "idle_camera_registration_not_performed"}

    def finish(self, completed, *, after_recording=None):
        self.release(completed, after_recording=after_recording)
        return self.finalize()


class SharedDutSession:
    """One leased release group with durable per-child rollback and NORMAL return.

    This Python-only opt-in never weakens stand-alone restoration. A cached
    baseline is reusable only across an unchanged, independently identified
    maintenance boot while the same DUT lease remains held.
    """

    def __init__(self, directory, *, held_lease, serial):
        self.directory = Path(directory)
        self.pending_path = self.directory / "session-return.json"
        self.lease = held_lease
        self.serial = serial
        self.original = self.usb_identity = self.expected = None
        self.cache = None
        self.pending_child = None
        self.pending_readback = None
        self.admission_return = None
        self.fault = None
        self.active = False
        self.final_status = None
        self._args = None

    def __enter__(self):
        if self.lease is None or self.lease.fd is None:
            raise Incomplete("Shared DUT session requires its live outer lease")
        private_output(str(self.directory))
        self.active = True
        self._save("awaiting_first_child")
        return self

    def _save(self, stage):
        atomic_json(self.pending_path, {"schema": 1, "stage": stage,
            "serial": self.serial, "original": self.original,
            "usb_identity": self.usb_identity, "expected": self.expected,
            "pending_child": str(self.pending_child) if self.pending_child else None,
            "last_child": self.cache.get("directory") if self.cache else None,
            "fault": self.fault, "final_status": self.final_status,
            "restoration": "verified" if stage == "returned" else "required"})

    def matches_boundary(self, status, identity):
        if not self.active or self.fault or self.pending_child is not None or self.lease.fd is None:
            return False
        try:
            expected = {"git": identity.get("git", identity.get("source", "")[:7]),
                        "image": identity.get("image", identity.get("elf", "")[:9])}
            verify_identity(status, expected)
            if (status.get("busy") is not False or type(status.get("boot")) is not int
                    or not 0 <= status["boot"] <= 0xffffffff
                    or type(status.get("slot")) is not int or status["slot"] not in range(3)
                    or type(status.get("persist")) is not int or status["persist"] not in range(6)
                    or type(status.get("enabled")) is not bool):
                return False
            if self.original is None:
                return status.get("mode") == "normal" and status.get("driveReady") is True
            if self.admission_return is not None:
                return status == self.admission_return["final_status"]
            return (self.cache is not None and status.get("mode") == "maintenance"
                    and status.get("boot") == self.cache["status"]["boot"]
                    and all(status.get(key) == self.cache["status"].get(key)
                            for key in ("git", "image", "slot", "persist", "enabled")))
        except (Incomplete, KeyError, TypeError, AttributeError):
            return False

    def attach(self, runner, current):
        if not self.matches_boundary(current, runner.expected):
            raise Incomplete("Shared DUT admission does not match its verified previous boundary")
        identity = tuple(runner.link.identity or ())
        if len(identity) != 4 or identity[:2] != ("serial_number", self.serial):
            raise Incomplete("Shared DUT session selected a different USB board")
        if self.usb_identity is not None and identity != self.usb_identity:
            raise Incomplete("Shared DUT USB identity changed between cases")
        if self.original is None:
            self.original = deepcopy(current)
            self.usb_identity = identity
            self.expected = dict(runner.expected)
        self._args = runner.args
        self.pending_child = runner.directory
        self._save("child_active")
        runner.plan["shared_session"] = {"receipt": str(self.pending_path),
            "original_mode": "normal", "admission": "fresh" if self.cache is None else "cached",
            "initial_status": deepcopy(current),
            "source_child": self.cache["directory"] if self.cache else None,
            "source_journal_sha256": self.cache["journal_sha256"] if self.cache else None}
        if self.cache is None and runner.args.suite == "warning":
            runner.plan["shared_session"]["camera_admission_policy"] = RECIPE_CAMERA_POLICY
        if current["mode"] == "maintenance" and runner.args.suite == "acceptance":
            runner.plan["shared_session"]["camera_admission_policy"] = PROFILE_CAMERA_POLICY

    def baseline(self, runner, maintenance):
        if self.cache is None:
            return None
        if (tuple(runner.link.identity or ()) != self.usb_identity
                or maintenance != self.cache["status"]
                or self.pending_child != runner.directory):
            raise Incomplete("Shared baseline has a different USB identity or maintenance boot")
        journal_path = Path(self.cache["directory"]) / "recovery.json"
        if hashlib.sha256(journal_path.read_bytes()).hexdigest() != self.cache["journal_sha256"]:
            raise Incomplete("Shared baseline source journal changed")
        # The DUT lease cannot exclude a browser on the maintenance AP.
        # Reuse the proved durability boundary, never stale mutable contents.
        snapshot = runner.http.snapshot()
        raw, profiles = runner.device.backup()
        drift = differences(semantic_snapshot(self.cache["snapshot"]), semantic_snapshot(snapshot))
        if drift or raw != self.cache["raw"] or not usb.same_bundle(profiles, self.cache["profiles"]):
            raise Incomplete("Settings changed between shared DUT cases: " + ", ".join(drift[:12]))
        documents = runner.full_profiles(snapshot) if self.cache["documents"] is not None else None
        if documents != self.cache["documents"]:
            raise Incomplete("Saved profile documents changed between shared DUT cases")
        result = deepcopy(self.cache)
        result.update(snapshot=snapshot, raw=raw, profiles=profiles, documents=documents)
        runner.plan["shared_session"]["fresh_readback_verified"] = True
        return result

    def wait_ready(self, device, status):
        """A valid busy state may settle; an unexpected reboot cannot."""
        deadline = time.monotonic() + getattr(device, "mode_timeout", 45)
        original = deepcopy(status)
        while True:
            verify_identity(status, self.expected)
            if (type(status.get("boot")) is not int or not 0 <= status["boot"] <= 0xffffffff
                    or type(status.get("slot")) is not int or status["slot"] not in range(3)
                    or type(status.get("persist")) is not int or status["persist"] not in range(6)
                    or type(status.get("enabled")) is not bool):
                raise Incomplete("Shared return lacks complete runtime identity and configuration")
            if any(status.get(key) != original.get(key) for key in ("mode", "boot", "slot", "persist", "enabled")):
                raise Incomplete("Shared return changed its boot or runtime configuration while settling")
            if (status.get("busy") is False
                    and (status.get("mode") != "normal" or status.get("driveReady") is True)):
                return status
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise Incomplete("Shared DUT return did not settle within its readiness budget")
            time.sleep(min(.1, remaining))
            status = device.status(timeout=min(2, remaining), attempts=1)

    def record_return(self, runner, snapshot, raw, profiles, final, documents):
        if (self.lease.fd is None or self.pending_child != runner.directory or final.get("mode") != "maintenance"
                or final.get("busy") is not False or tuple(runner.link.identity or ()) != self.usb_identity):
            raise Incomplete("Shared DUT return did not preserve its selected maintenance boundary")
        verify_identity(final, self.expected)
        self.cache = {"snapshot": deepcopy(snapshot), "raw": bytes(raw),
            "profiles": deepcopy(profiles), "documents": deepcopy(documents),
            "status": deepcopy(final), "directory": str(runner.directory),
            "journal_sha256": hashlib.sha256(runner.journal.path.read_bytes()).hexdigest()}
        self.admission_return = None
        self.pending_child = None
        self._save("child_restored")

    def fail(self, reason, child=None):
        if self.fault is None:
            self.fault = str(reason)
        if child is not None and self.pending_child is None:
            self.pending_child = Path(child)
        self._save("recovery_required")

    def _verify_pending_record(self, directory):
        if self.pending_path.is_symlink():
            raise Incomplete("Refusing a linked shared pending record")
        record = json.loads(self.pending_path.read_bytes())
        if (record.get("stage") != "recovery_required" or record.get("restoration") != "required"
                or record.get("original") != self.original or record.get("expected") != self.expected
                or record.get("pending_child") != str(directory) or record.get("fault") != self.fault
                or record.get("serial") != self.serial or tuple(record.get("usb_identity", ())) != self.usb_identity):
            raise Incomplete("Shared pending record does not name this live child")

    def accept_verified_standalone_return(self, directory, proof):
        """Close a separately verified NORMAL return without authorizing another case."""
        if (not self.active or self.lease.fd is None or not self.fault or self.pending_child != directory
                or self.pending_readback is not None or self.cache is not None or self.admission_return is not None
                or self.original is None or not getattr(self._args, "evidence_only", False)):
            raise Incomplete("Standalone recovery does not own this live child")
        self._verify_pending_record(directory)
        receipt = directory / "standalone-return.json"
        try:
            if (receipt.is_symlink() or not receipt.is_file() or not isinstance(proof, dict)
                    or digest(json.loads(receipt.read_bytes())) != digest(proof)
                    or proof.get("operation") != "standalone_restore" or proof.get("acquisition") != "INCOMPLETE"):
                raise Incomplete("Standalone return lacks its verified receipt")
        except (OSError, TypeError, ValueError) as exc:
            raise Incomplete("Unreadable standalone return receipt") from exc
        evidence = proof.get("evidence")
        required = {"result.json", "restoration-result.json", "recovery.json"}
        if not isinstance(evidence, dict) or not required <= evidence.keys():
            raise Incomplete("Standalone return lacks required evidence")
        for name, expected in evidence.items():
            if not isinstance(name, str) or not re.fullmatch(r"[A-Za-z0-9_-][A-Za-z0-9_.-]*", name):
                raise Incomplete("Unsafe standalone return evidence name")
            path = directory / name
            if path.is_symlink() or not path.is_file():
                raise Incomplete("Standalone return requires regular evidence files")
            with path.open("rb") as stream:
                if hashlib.file_digest(stream, "sha256").hexdigest() != expected:
                    raise Incomplete("Standalone return evidence changed after verification")
        final = proof.get("final_status")
        saved = RecoveryJournal.load(directory).value
        if (not isinstance(final, dict) or final != saved.get("final_status") or saved["restoration"] != "verified"
                or tuple(saved["usb_identity"]) != self.usb_identity or saved["identity"] != self.original
                or final.get("mode") != "normal" or final.get("driveReady") is not True
                or final.get("busy") is not False or final.get("boot") == self.original["boot"]
                or any(final.get(key) != self.original[key] for key in ("git", "image", "slot", "persist", "enabled"))):
            raise Incomplete("Standalone return does not match the original board and settings")
        # Leave the durable pending marker in place until __exit__ verifies NORMAL.
        self.pending_child = self.fault = None

    def recheck_return(self, directory, *, admission_baseline=None):
        """A live failed child can supply one separate, read-only return proof."""
        runner = self.pending_readback
        if runner is None:
            return None
        if (not self.active or self.lease.fd is None or not self.fault
                or self.pending_child != directory or runner.directory != directory):
            raise Incomplete("Readback recovery does not own this live child")
        self.pending_readback = None
        self._verify_pending_record(directory)
        proof = runner.recheck_return(admission_baseline=admission_baseline)
        if proof["kind"] == "pre_admission":
            self.admission_return = proof
            self.pending_child = None
        self.fault = None
        self._save("child_restored")
        return proof

    def invalidate(self):
        self.cache = None

    def __exit__(self, exc_type, exc, traceback):
        try:
            if self.lease.fd is None:
                raise Incomplete("Shared DUT return lost its exclusive lease")
            if self.original is not None:
                # A separate log keeps the original child evidence immutable.
                # A failed rollback still gets a best-effort NORMAL return,
                # with the child recovery folder retained in the pending marker.
                link = LoggedLink(self._args.port, self.directory / "usb-return.ndjson", self.usb_identity)
                try:
                    device = usb.Device(usb.Client(link))
                    actual = device.status()
                    if tuple(link.identity or ()) != self.usb_identity:
                        raise Incomplete("Shared session return selected a different USB board")
                    verify_identity(actual, self.expected)
                    final = device.mode("normal", actual)
                    final = self.wait_ready(device, final)
                    verify_identity(final, self.expected)
                    if (final.get("mode") != "normal" or final.get("driveReady") is not True
                            or final.get("busy") is not False):
                        raise Incomplete("Shared session did not return V2 to NORMAL")
                    self.final_status = final
                finally:
                    link.finish()
            if self.pending_child is not None or self.fault:
                self._save("recovery_required")
                raise Incomplete(f"Shared DUT cleanup needs inspection: {self.pending_path}")
            self._save("returned")
        except BaseException as error:
            if self.fault is None:
                self.fault = str(error)
            self._save("recovery_required")
            raise
        finally:
            self.active = False
        return False


class Runner:
    def __init__(self, args, directory: Path):
        self.args, self.directory = args, directory
        self.journal = RecoveryJournal.load(directory) if args.command == "restore" else None
        saved_connection = self.journal.value.get("connection", {}) if self.journal else {}
        self.connection = {
            "base_url": args.base_url or saved_connection.get("base_url", DEFAULT_BASE_URL),
            "ssid": args.ssid or saved_connection.get("ssid", DEFAULT_SSID),
        }
        self.http = HttpDevice(self.connection["base_url"])
        self.http.record_transport = self.record_transport
        self.transport_phase = args.command
        self.http_mutations = []
        self.return_checkpoint = None
        self._last_normal_status = None
        if getattr(args, "shared_session", None) is not None:
            self._http_request = self.http.request
            self.http.request = self.record_http_request
            atomic_json(self.directory / "http-mutations.json", self.http_mutations)
        self.connection["base_url"] = self.http.base_url
        identity = self.journal.value["usb_identity"] if self.journal else None
        stamp = time.time_ns()
        self.link = LoggedLink(args.port, directory / f"usb-{stamp}.ndjson", identity)
        self.link.responsive_reads = getattr(args, "shared_session", None) is not None
        self.device = usb.Device(usb.Client(self.link))
        self.expected = (self.journal.value["identity"] if self.journal else
                         {"git": args.git[:7], "image": args.image})
        self.camera = self.replay = self.browser = None
        self.capture_finished = False
        self.checks = []
        self.plan = {"schema": 1, "identity": self.expected, "suite": args.suite,
                     "previews": [], "replays": [], "capture_completed": False,
                     "timing_tolerance_s": args.tolerance,
                     "persistence_policy": "busy_preserving_retry_v1", "persistence_writes": [],
                     "host_source": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT,
                                                             text=True).strip()}
        self.plan["host_tool_sha256"] = {
            str(path.relative_to(ROOT)): hashlib.sha256(path.read_bytes()).hexdigest()
            for path in [Path(__file__), ROOT / "scripts/usb_profiles.py", ROOT / "scripts/fatfs_names.py",
                         *(ROOT / "scripts/bench").glob("*.py"),
                         *(path for path in (ROOT / "include/FreeSansBold24pt7b.h",) if path.is_file()),
                         *(path for path in (ROOT / "tools/android-observer").rglob("*")
                           if path.is_file() and path.suffix in {".java", ".xml", ".py"})]}
        self._last_progress = 0.0
        self.check_cancelled = getattr(args, "check_cancelled", None) if args.command == "run" else None

    def record_transport(self, receipt):
        path = self.directory / "http-transport.ndjson"
        if path.is_symlink():
            raise Incomplete("Refusing a linked HTTP receipt log")
        with path.open("a") as stream:
            stream.write(json.dumps({**receipt, "scenario_phase": self.transport_phase}, sort_keys=True) + "\n")

    def record_http_request(self, endpoint, fields=None, **kwargs):
        if fields is None or endpoint in ("/api/display/preview", "/api/display/preview/clear"):
            return self._http_request(endpoint, fields, **kwargs)
        record = {"endpoint": endpoint, "fields": deepcopy(fields), "started_ns": time.monotonic_ns(),
                  "outcome": "unknown"}
        self.http_mutations.append(record)
        atomic_json(self.directory / "http-mutations.json", self.http_mutations)
        try:
            response = self._http_request(endpoint, fields, **kwargs)
            record.update(outcome="responded", response=response)
            return response
        except DeviceHttpError as error:
            record.update(outcome="rejected", status=error.status)
            raise
        except DeviceTransportError as error:
            if error.receipt["write_outcome"] == "not_dispatched":
                record["outcome"] = "not_dispatched"
            raise
        finally:
            record["finished_ns"] = time.monotonic_ns()
            atomic_json(self.directory / "http-mutations.json", self.http_mutations)

    def status(self):
        actual = self.device.status()
        verify_identity(actual, self.expected)
        if actual["mode"] == "normal":
            self._last_normal_status = deepcopy(actual)
        return actual

    def initial_status(self):
        # Opening USB can restart a slow storage boot. Only this initial,
        # read-only admission shares the existing controlled-boot budget.
        client = self.device.client
        deadline = client.clock() + self.device.mode_timeout
        last = None
        while client.clock() < deadline:
            try:
                actual = self.device.status(timeout=min(2., deadline - client.clock()),
                                            attempts=1, deadline=deadline)
            except usb.TransportError as exc:
                last = exc
            else:
                verify_identity(actual, self.expected)
                if client.clock() >= deadline:
                    break
                return actual
            client.sleep(min(.1, max(0., deadline - client.clock())))
        raise usb.TransportError("Initial USB status was not confirmed within the startup deadline") from last

    def verify_http_peer(self, deadline: float) -> None:
        # The device logs a rejected, unlisted GET on its own USB port. Correlate
        # that line with this request before a browser can change any settings.
        path = "/api/bench-peer-" + secrets.token_hex(16)
        try:
            self.http.request(path, timeout_s=deadline - time.monotonic())
        except DeviceHttpError as exc:
            if exc.status != 404:
                raise
        else:
            raise Incomplete("Unexpected HTTP response to device identity check")

        expected = f"[HTTP] REJECT unlisted static path {path}\n".encode()
        pending = b""
        read_until = min(deadline, time.monotonic() + 3.)
        while time.monotonic() < read_until:
            pending += self.link.read(4096)
            if expected in pending and time.monotonic() < read_until:
                return
            pending = pending[-len(expected):]
        raise Incomplete("Maintenance HTTP peer did not identify itself on the selected USB device")

    def mode(self, target: str):
        original = self.status()
        if (target == "maintenance" and original["mode"] != "maintenance"
                and getattr(getattr(self, "args", None), "shared_session", None) is not None):
            return self._maintenance_with_association(original)
        actual = self.device.mode(target, original)
        verify_identity(actual, self.expected)
        if actual["mode"] == "normal":
            self._last_normal_status = deepcopy(actual)
        if target == "maintenance":
            # Reassociation after a long normal-mode run can take over a
            # minute. Keep this host-only wait separate from behavior timing.
            deadline = time.monotonic() + MAINTENANCE_JOIN_SECONDS
            last = None
            first_probe = True
            while time.monotonic() < deadline:
                try:
                    budget = deadline - time.monotonic()
                    # An AP just restarted. Test an already restored route
                    # quickly before spending the normal HTTP timeout waiting
                    # on an association that networksetup can initiate now.
                    probe_budget = min(budget, MAINTENANCE_FAST_PROBE_SECONDS) if first_probe else budget
                    first_probe = False
                    self.http.display(timeout_s=probe_budget)
                    if time.monotonic() >= deadline:
                        break
                    self.verify_http_peer(deadline)
                    return actual
                except Exception as exc:
                    last = exc
                    remaining = deadline-time.monotonic()
                    if remaining <= 0:
                        break
                    try_join_maintenance_wifi(ssid=self.connection["ssid"], timeout_s=min(30, remaining))
                    time.sleep(min(.25, max(0., deadline-time.monotonic())))
            raise Incomplete(f"Maintenance website could not be reached and verified on the selected USB device: {last}") from last
        return actual

    def _maintenance_with_association(self, original):
        """Overlap only host association with USB restart and read-only probes."""
        association = MaintenanceAssociation(ssid=self.connection["ssid"],
            deadline=time.monotonic() + getattr(self.device, "mode_timeout", 45) + MAINTENANCE_JOIN_SECONDS)
        try:
            association.start()
            actual = self.device.mode("maintenance", original)
            verify_identity(actual, self.expected)
            deadline = time.monotonic() + MAINTENANCE_JOIN_SECONDS
            association.limit_deadline(deadline)
            last = None
            while time.monotonic() < deadline:
                if getattr(self, "check_cancelled", None):
                    self.check_cancelled()
                try:
                    self.http.display(timeout_s=min(MAINTENANCE_FAST_PROBE_SECONDS, deadline - time.monotonic()))
                except Exception as exc:
                    last = exc
                else:
                    # A failed close is terminal. Never authorize a write or
                    # another USB transition with a host command still running.
                    association.close()
                    association = None
                    try:
                        if time.monotonic() >= deadline:
                            break
                        self.http.display(timeout_s=deadline - time.monotonic())
                        if time.monotonic() >= deadline:
                            break
                        self.verify_http_peer(deadline)
                        return actual
                    except Exception as exc:
                        last = exc
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    break
                if association is None:
                    association = MaintenanceAssociation(ssid=self.connection["ssid"], deadline=deadline)
                    association.start()
                time.sleep(min(.25, remaining))
            if getattr(self.args, "suite", None) == "k-volume" and recoverable_readback(last):
                raise MaintenanceReadbackInterrupted(actual, last) from last
            raise Incomplete(f"Maintenance website could not be reached and verified on the selected USB device: {last}") from last
        finally:
            if association is not None:
                association.close()

    def pump(self):
        if self.check_cancelled:
            self.check_cancelled()
        self.link.read(4096)
        if self.camera and not self.capture_finished:
            if not isinstance(self.camera, IdleCameraAdmission):
                problem = self.camera.health_problem()
                if problem:
                    raise Incomplete("Camera capture failed: " + problem)
            require_space(self.directory, 1_000_000_000)
        now = time.monotonic()
        if now - self._last_progress >= 20:
            stage = "preparing idle registration" if isinstance(self.camera, IdleCameraAdmission) else "recording"
            progress(stage + "; device operations remain bounded")
            self._last_progress = now

    def admit_idle_camera(self, normal):
        """Register SCAN on the recipe's own normal boot before any replay."""
        if not isinstance(self.camera, IdleCameraAdmission):
            return
        if self.replay is not None or self.capture_finished:
            raise Incomplete("Idle camera registration must precede controlled replay")
        actual = self.status()
        keys = ("git", "image", "boot", "mode", "slot", "persist", "enabled")
        if (actual.get("mode") != "normal" or actual.get("driveReady") is not True
                or any(actual.get(key) != normal.get(key) for key in keys)):
            raise Incomplete("Idle camera registration lacks the recipe's observed NORMAL boot")
        self.wait(2)
        started = time.monotonic_ns()
        self.camera = CaptureSession(self.camera.directory)
        self.camera.start()
        after = self.status()
        if any(after.get(key) != actual.get(key) for key in keys):
            raise BehaviorFailure("DUT boot or runtime configuration changed during idle camera registration")
        policy = self.plan["shared_session"].get("camera_admission_policy", RECIPE_CAMERA_POLICY)
        self.plan["camera_admission"] = {"policy": policy, "suite": self.args.suite,
            "normal_status": actual, "started_ns": started, "completed_ns": time.monotonic_ns()}
        atomic_json(self.directory / "observations.json", self.plan)

    def wait(self, seconds: float):
        until = time.monotonic() + seconds
        while time.monotonic() < until:
            self.pump()
            time.sleep(.05)

    def browser_open(self):
        self.browser = BrowserDriver(self.connection["base_url"], self.directory / "browser",
                                     headless=not self.args.headed,
                                     evidence_only=self.args.evidence_only and self.args.suite in (*VISUAL_SUITES, "profiles"))
        self.browser.__enter__()

    def save_display(self, patch: dict, label: str, *, require_change: bool = False, preview_trial=False):
        current = self.http.display()
        target = canonical_display({**current, **patch})
        if target == current:
            if require_change:
                raise Incomplete("Color trial requires a settings change before browser Save: " + label)
            return target
        self.journal.validate_display_change(current, patch)
        self.journal.display_intent(patch)
        result = self.browser.save_display(patch, current)
        atomic_json(self.directory / f"{label}-browser.json", result)
        if result["result"] == "FAIL":
            raise BehaviorFailure("Website Save failed verified readback: " + label)
        captured = (result["result"] == "CAPTURED" and self.args.evidence_only
                    and result.get("post_count") == 1 and result.get("post_status") == 200
                    and result.get("blocked_requests") == [] and not result.get("browser_close_error"))
        if result["result"] != "PASS" and not captured:
            raise Incomplete("Website Save did not complete unambiguously: " + label)
        actual = self.http.display()
        if captured:
            atomic_json(self.directory / f"{label}-browser.json",
                        {**result, "submitted": target, "independent_readback": actual})
        if actual != target:
            if not captured:
                raise BehaviorFailure("Independent display readback differs from the submitted setting")
            # The preview measures the save itself. Other encounters depend on
            # the requested palette being in place before they can start.
            if not preview_trial or any(actual[k] != current[k] for k in current.keys() - patch.keys()):
                raise Incomplete("Required display setup or an unrelated setting changed")
            self.journal.validate_display_change(actual, patch)
        return actual

    def preview(self, label: str, target: dict, bars: list[str], band_mode: bool, readback=None):
        before_status = self.status()
        if before_status["mode"] != "maintenance":
            raise Incomplete("Preview requires confirmed maintenance mode")
        before, after = self.http.preview_start()
        if after - before > 500_000_000:
            raise Incomplete("Preview start response uncertainty exceeds the observation budget")
        self.wait(PREVIEW_SECONDS)
        ended = time.monotonic_ns()
        self.http.request("/api/display/preview/clear", {})
        after_status = self.status()
        if any(after_status[key] != before_status[key]
               for key in ("git", "image", "mode", "boot", "slot", "persist", "enabled")):
            raise BehaviorFailure("DUT mode/boot/profile changed during preview")
        colors = ({"10.525": "red", "24.150": "green", "33.800": "blue", "34.700": "blue"}
                  if band_mode else {frequency: next(key for key, value in SENTINELS.items() if value == target["freq"])
                                     for frequency in ("10.525", "24.150", "33.800", "34.700")})
        self.plan["previews"].append({"label": label, "request_before_ns": before,
                                      "request_after_ns": after, "ended_ns": ended,
                                      "display_readback": target if readback is None else readback,
                                      "expected_frequency_colors": colors, "expected_bars": bars})
        atomic_json(self.directory / "observations.json", self.plan)

    def colors(self, *, exercise_boot=None):
        trials = [(name, trial_patch(color, bars, band_mode=band), bars, band)
                  for name, color, bars, band in (("custom_a", "magenta", BARS_A, False),
                                                  ("custom_b", "cyan", BARS_B, False),
                                                  ("band_colors", "magenta", BARS_B, True))]
        current = self.http.display()
        if all(current[key] == value for key, value in trials[0][1].items()):
            # Keep the three optical trials, but each must exercise a real Save.
            trials = trials[1:] + trials[:1]
        first_display = None
        for name, patch, bars, band in trials:
            progress("checking saved colors: " + name)
            saved = self.save_display(patch, name, require_change=True, preview_trial=True)
            target = canonical_display({**saved, **patch})
            self.preview(name + "_saved", target, bars, band, saved)
            if exercise_boot is None:
                self.mode("normal")
                self.mode("maintenance")
            else:
                # Each audio phase already proves a fresh drive-ready boot,
                # the replay peer and a return to the same maintenance site.
                if first_display is None:
                    first_display = saved
                exercise_boot()
            retained = self.http.display()
            if retained != target and not getattr(self.args, "evidence_only", False):
                raise BehaviorFailure("Display setting did not survive normal reboot: " + name)
            self.preview(name + "_rebooted", target, bars, band, retained)
        if exercise_boot is not None:
            # Match the first audible Ka encounter for both mute and recovery.
            if self.save_display(trials[0][1], "ka_control_palette", require_change=True) != first_display:
                raise Incomplete("Ka control display changed before speaker mute")

    def run_replay(self, name: str, scenario: str, persist: int):
        before = self.status()
        if before["mode"] != "normal" or before["persist"] != persist:
            raise Incomplete("Normal firmware does not report the selected persistence")
        self.replay = ReplaySession(Path(self.args.replay_executable),
                                    self.directory / name, scenario)
        self.replay.start()
        completed = False
        tails = []
        try:
            self.replay.wait_complete(timeout_s=150, pump=self.pump)
            tails.append(self.replay.hold_quiet(6, pump=self.pump))
            if scenario == "clearance":
                self.replay.restart()
                self.replay.wait_complete(timeout_s=30, pump=self.pump)
                tails.append(self.replay.hold_quiet(6, pump=self.pump))
            completed = True
        finally:
            result = self.replay.finish(completed)
            self.replay = None
        if not result["lifecycle_completed"]:
            raise Incomplete("Replay lifecycle or graceful termination was not confirmed")
        after = self.status()
        if after["boot"] != before["boot"] or after["mode"] != "normal":
            raise BehaviorFailure("Unexpected reboot during the alert replay")
        if any(after[key] != before[key] for key in ("persist", "slot", "enabled")):
            raise Incomplete("Replay selected a different slot or persistence policy")
        record = {"name": name, "scenario": scenario, "persistence_s": persist, "tails": tails,
                  "result_file": name + "/behavior_replay_result.json"}
        self.plan["replays"].append(record)
        atomic_json(self.directory / "observations.json", self.plan)

    def set_persistence(self, slot, before, value):
        """Retain every write/refusal before another phase changes the device."""
        path = self.directory / f"persistence-write-{time.time_ns()}.json"
        self.http.persistence(slot, before, value, evidence_path=path)
        self.plan["persistence_writes"].append({"path": path.name,
            "sha256": hashlib.sha256(path.read_bytes()).hexdigest()})
        atomic_json(self.directory / "observations.json", self.plan)

    def clearance(self):
        # Conspicuous known optics; the recovery record owns every changed field.
        patch = trial_patch("red", BARS_A)
        patch.update(bogey=0xF800, arrowFront=0xF800, arrowSide=0xF800, arrowRear=0xF800,
                     muted=0x7BEF, persisted=0x7BEF)
        self.save_display(patch, "clearance_palette")
        for persist in (0, 3):
            progress(f"checking alert disappearance with {persist}-second persistence")
            slots = self.http.request("/api/autopush/slots")
            slot = slots["activeSlot"]
            self.journal.validate_persistence_change(slots, slot)
            self.journal.persistence_intent(slot, persist)
            self.set_persistence(slot, slots, persist)
            self.http.request("/api/display/preview/clear", {})
            self.mode("normal")
            self.run_replay(f"persistence-{persist}", "persistence", persist)
            self.observe_replay_target()
            self.mode("normal")
            self.run_replay(f"clearance-{persist}", "clearance", persist)
            self.observe_replay_target()

    def observe_replay_target(self):
        """Bind natural last-connected metadata to this controlled replay boot."""
        normal = self.status()
        if normal["mode"] != "normal":
            raise Incomplete("Replay target observation requires its normal boot")
        self.mode("maintenance")
        captured = self.http.request("/api/v1/current")
        atomic_json(self.directory / f"replay-target-{normal['boot']}.json", captured)
        if getattr(self.args, "replay_peer", None) is not None and captured.get("address") != self.args.replay_peer.address:
            raise Incomplete("Detector capture differs from the selected replay peer")
        self.journal.admit_replay_target(captured, normal["boot"])

    def warning(self):
        """Exercise the zero-volume warning without acquiring any microphone."""
        if not self.args.real_v1_off:
            raise Incomplete("Warning replay requires the real detector to be off")
        self.save_display({"brightness": 200, "hideBatteryIcon": False,
                           "hideProfileIndicator": False, "hideBleIcon": False}, "warning-display")
        audio = self.http.request("/api/audio/settings")
        patch = {"voiceVolume": 0, "speedMuteEnabled": False, "stealthEnabled": False}
        self.journal.audio_intent(audio, patch)
        self.recovery_write("warning-audio", "/api/audio/settings", patch)
        configured_audio = self.http.request("/api/audio/settings")
        if configured_audio != {**audio, **patch}:
            raise Incomplete("Warning fixture audio configuration did not read back")
        slots = self.http.request("/api/autopush/slots")
        self.journal.autopush_intent(slots, False)
        if slots["enabled"]:
            self.recovery_write("warning-autopush", "/api/autopush/activate",
                                {"slot": slots["activeSlot"], "enable": False})
            actual = self.http.request("/api/autopush/slots")
            if actual != {**slots, "enabled": False}:
                raise Incomplete("Warning fixture AutoPush configuration did not read back")
            slots = actual
        slot = slots["activeSlot"]
        self.journal.validate_persistence_change(slots, slot)
        self.journal.persistence_intent(slot, 0)
        self.set_persistence(slot, slots, 0)
        configured_slots = self.http.request("/api/autopush/slots")
        self.http.request("/api/display/preview/clear", {})
        before = self.mode("normal")
        if before["persist"] != 0 or before["enabled"] is not False:
            raise Incomplete("Warning fixture requires zero persistence and disabled AutoPush")
        if getattr(self.args, "shared_session", None) is not None:
            self.admit_idle_camera(before)
        self.replay = ReplaySession(Path(self.args.replay_executable), self.directory / "warning",
                                    "warning", authored=warning_scenario(), detector_volume=0)
        self.replay.start()
        completed = False
        try:
            idle = self.replay.release_after_idle(7, pump=self.pump)
            self.replay.wait_complete(timeout_s=40, pump=self.pump)
            tail = self.replay.hold_quiet(30, pump=self.pump)
            completed = True
        finally:
            result = self.replay.finish(completed)
            self.replay = None
        if not result["lifecycle_completed"]:
            raise Incomplete("Warning replay did not close completely")
        after = self.status()
        if before != after:
            raise Incomplete("Warning replay changed DUT boot or runtime identity")
        self.observe_replay_target()
        target_path = self.directory / f"replay-target-{before['boot']}.json"
        if (self.http.request("/api/audio/settings") != configured_audio
                or self.http.request("/api/autopush/slots") != configured_slots):
            raise Incomplete("Warning fixture configuration was not retained")
        paths = ["warning/warning-input.json", "warning/replay_scenario.json",
                 "warning/behavior_replay_result.json", "warning/launch-intent.json", target_path.name]
        self.plan["warning"] = {"normal_before": before, "normal_after": after, "idle": idle, "tail": tail,
            "audio": configured_audio, "slots": configured_slots, "target_file": target_path.name,
            "admitted_target": self.journal.value["replay_target"],
            "artifacts": {name: hashlib.sha256((self.directory / name).read_bytes()).hexdigest() for name in paths}}
        atomic_json(self.directory / "observations.json", self.plan)

    def full_profiles(self, snapshot):
        return {row["name"]: self.http.wait_profile_readable(row["name"])
                for row in snapshot["backup"]["profiles"]}

    def profile_checkpoint(self, expected, label):
        snapshot = self.http.snapshot()
        documents = self.full_profiles(snapshot)
        raw, bundle = self.device.backup()
        (self.directory / (label + "-usb.json")).write_bytes(raw)
        atomic_json(self.directory / (label + "-http.json"), snapshot)
        atomic_json(self.directory / (label + "-profiles.json"), documents)
        originals = self.journal.value["profile_documents"]
        wanted = {**originals, **({expected["name"]: expected} if expected is not None else {})}
        if documents != wanted:
            raise BehaviorFailure("Complete saved profiles differ at " + label)
        comparable, comparable_bundle = deepcopy(snapshot), deepcopy(bundle)
        if expected is not None:
            name = expected["name"]
            comparable["backup"]["profiles"] = [row for row in comparable["backup"]["profiles"] if row["name"] != name]
            comparable_bundle["profiles"] = [row for row in comparable_bundle["profiles"] if row["name"] != name]
            if self.journal.owned_profile(documents, snapshot["slots"]) != name:
                raise Incomplete("Temporary profile ownership was not preserved")
        drift, metadata = self.journal.restoration_differences(comparable)
        if drift or not usb.same_bundle(self.journal.value["profiles"], comparable_bundle):
            raise BehaviorFailure("Unrelated configuration changed during profile test: " + ", ".join(drift))
        atomic_json(self.directory / (label + "-comparison.json"), {"differences": drift, "runtime_metadata": metadata})
        return documents

    def profiles(self):
        from behavior_browser import profile_storage_document
        originals = self.journal.value["profile_documents"]
        if len(originals) >= usb.MAX_PROFILE_COUNT:
            raise Incomplete("No temporary profile slot is available; original profiles are preserved")
        # Firmware retains a deletion record per name. Keep the filename
        # stable and make the exact documents unique to this journal.
        name = TEMPORARY_PROFILE
        slots = self.journal.value["baseline"]["slots"]["slots"]
        occupied = [*originals, *(slot["profile"] for slot in slots)]
        if any(key.lower() == name.lower() or usb.profile_name_key(key) == usb.profile_name_key(name)
               for key in occupied):
            raise Incomplete("Temporary profile identity is already occupied")
        owner = secrets.token_hex(12)
        initial = profile_storage_document(name, "Automated acceptance create " + owner)
        edited = {**initial, "description": "Automated acceptance edit " + owner}
        rejected = profile_storage_document(name, "Rejected duplicate " + owner)
        self.device.client.attempts = 1
        token = self.browser.prepare_profile_collision(rejected, list(originals))

        def accepted(label, receipt):
            atomic_json(self.directory / (label + "-browser.json"), receipt)
            if receipt.get("result") == "FAIL":
                raise BehaviorFailure("Shipping profile operation failed: " + label)
            status = receipt.get("post_status")
            captured = (self.args.evidence_only and receipt.get("result") == "CAPTURED"
                        and receipt.get("post_count") == 1 and receipt.get("blocked_requests") == []
                        and (status == 200 or (label == "profiles_collision" and status in range(400, 500))))
            if receipt.get("result") != "PASS" and not captured:
                raise Incomplete("Shipping profile operation is uncertain: " + label)
            if receipt.get("browser_closed") is not True:
                raise Incomplete("Profile page closure was not confirmed: " + label)
            if not self.args.evidence_only:
                self.checks.append({"check": label, "result": "PASS"})

        try:
            self.profile_checkpoint(None, "profiles-before-create")
            self.journal.profile_intent("create", None, initial)
            accepted("profiles_create", self.browser.profile_create(initial, list(originals)))
            self.profile_checkpoint(initial, "profiles-created")
            self.journal.profile_intent("edit", initial, edited)
            accepted("profiles_edit", self.browser.profile_edit(initial, edited))
            self.profile_checkpoint(edited, "profiles-edited")
            accepted("profiles_collision", self.browser.profile_collision(token))
            self.profile_checkpoint(edited, "profiles-collision")
        finally:
            self.browser.discard_profile_collision(token)
            self.device.client.attempts = 3
        normal = self.mode("normal")
        # In shared acceptance, this is the first drive-ready idle panel.
        # Profile operations use browser and USB evidence. Register before
        # the first optical preview and retain all subsequent camera frames.
        if isinstance(self.camera, IdleCameraAdmission):
            self.admit_idle_camera(normal)
        self.mode("maintenance")
        self.profile_checkpoint(edited, "profiles-rebooted")
        accepted("profiles_retention", self.browser.profile_reload(edited))
        self.journal.profile_intent("delete", edited, None)
        accepted("profiles_delete", self.browser.profile_delete(edited))
        self.profile_checkpoint(None, "profiles-restored")

    def recovery_write(self, label, endpoint, fields):
        """Retain the one mutation response before independent restoration readback."""
        receipt = {"endpoint": endpoint, "fields": fields, "started_ns": time.monotonic_ns(),
                   "outcome": "unknown"}
        path = self.directory / f"recovery-{label}-{time.time_ns()}.json"
        atomic_json(path, receipt)
        try:
            receipt["response"] = self.http.request(endpoint, fields)
            receipt["outcome"] = "responded"
        except DeviceHttpError as exc:
            receipt.update(outcome="rejected", status=exc.status, response=exc.payload)
        except Exception as exc:
            receipt.update(outcome="unknown", exception_type=type(exc).__name__, error=str(exc))
        receipt["finished_ns"] = time.monotonic_ns()
        atomic_json(path, receipt)

    def read_restored_configuration(self, *, maintenance=None):
        started = time.monotonic_ns() if maintenance is not None else None
        after = self.http.snapshot()
        raw, profiles = self.device.backup()
        drift, metadata = self.journal.restoration_differences(after)
        drift.extend(self.journal.usb_differences(raw, profiles))
        documents = self.full_profiles(after) if "profile_documents" in self.journal.value else None
        if documents is not None:
            drift.extend(differences(self.journal.value["profile_documents"], documents, "profile_documents"))
        observation = {"snapshot": after, "differences": drift, "runtime_metadata": metadata}
        if maintenance is not None:
            if self.status() != maintenance:
                raise Incomplete("USB boundary changed during interrupted return readback")
            observation.update(maintenance=maintenance, started_ns=started, finished_ns=time.monotonic_ns())
        atomic_json(self.directory / f"restoration-{time.time_ns()}.json", observation)
        if drift:
            raise Incomplete("Final configuration differs from the saved baseline: " + ", ".join(drift[:12]))
        return after, raw, profiles, documents, metadata

    def verify_interrupted_return(self):
        """Observe both sides of a durability reboot without repeating a settings write."""
        saved = self.journal.value
        boundary = saved["interrupted_return"]
        start = saved["identity"]
        writes = self.directory / "http-mutations.json"
        if (self.args.command != "restore" or self.args.suite != "k-volume"
                or saved["restoration"] != "unverified" or start["mode"] != "normal"
                or saved.get("shared_session", {}).get("admission") != "fresh"
                or not saved.get("usb_profiles_sha256") or saved.get("replay_target")
                or saved.get("profile_intents") or (self.directory / "restoration-result.json").exists()
                or any(self.directory.glob("restoration-[0-9]*.json"))
                or writes.is_symlink() or hashlib.sha256(writes.read_bytes()).hexdigest() != boundary["http_mutations_sha256"]):
            raise Incomplete("Interrupted return lacks a fresh, unchanged settings and USB baseline")
        normal, maintenance = boundary["normal"], boundary["maintenance"]

        def check_boot(status, previous, mode):
            if (status["mode"] != mode or status["busy"] is not False
                    or (mode == "normal" and status.get("driveReady") is not True)
                    or (status["boot"] - previous["boot"]) % (1 << 32) not in range(1, 1 << 31)
                    or any(status[key] != start[key] for key in ("git", "image", "slot", "persist", "enabled"))):
                raise Incomplete("Interrupted return changed boot order, identity or settings")

        check_boot(normal, start, "normal")
        check_boot(maintenance, normal, "maintenance")
        if (self.status() != maintenance or tuple(self.link.identity or ()) != tuple(saved["usb_identity"])
                or self.mode("maintenance") != maintenance):
            raise Incomplete("Interrupted return did not find the original maintenance boundary")
        self.transport_phase = "return_readback"
        self.read_restored_configuration(maintenance=maintenance)
        reboot = self.mode("normal")
        check_boot(reboot, maintenance, "normal")
        second = self.mode("maintenance")
        check_boot(second, reboot, "maintenance")
        self.read_restored_configuration(maintenance=second)
        final = self.mode("normal")
        check_boot(final, second, "normal")
        self.journal.save(restoration="verified", stage="restored", final_status=final, runtime_metadata=None)
        return "verified"

    def record_shared_return(self, restored, baseline, normal, final, *, reused_test_boot=False):
        after, raw, profiles, documents, metadata = restored
        durable = {"policy": "unchanged_after_test_boot_v1" if reused_test_boot else "post_restore_reboot_v1",
                   "baseline_maintenance": baseline,
                   "normal_observed": normal, "final_status": final,
                   "usb_profiles_sha256": hashlib.sha256(raw).hexdigest(),
                   "http_mutations_sha256": hashlib.sha256((self.directory / "http-mutations.json").read_bytes()).hexdigest(),
                   "persistent_mutations": len(self.http_mutations)}
        self.journal.save(restoration="verified", stage="restored", final_status=final,
                          runtime_metadata=metadata, durable_return=deepcopy(durable))
        self.args.shared_session.record_return(self, after, raw, profiles, final, documents)
        return durable

    def recheck_return(self, *, admission_baseline):
        shared = self.args.shared_session
        original = (self.directory / "result.json").read_bytes()
        result = json.loads(original)
        if (result["operation"] != "run" or result["result"] != "INCOMPLETE" or result["cleanup_errors"]
                or result["restoration"] != "unverified" or result["candidate"] != self.expected
                or result["error"] != shared.fault or self.args.suite in JBV1_SUITES):
            raise Incomplete("Original child outcome does not authorize a readback recheck")
        writes = json.loads((self.directory / "http-mutations.json").read_bytes())
        if writes != self.http_mutations or any(w.get("outcome") != "responded" for w in writes):
            raise Incomplete("A child mutation is not resolved; readback cannot authorize another case")
        name = "restoration-result.json"
        if (self.directory / name).exists():
            raise Incomplete("A restoration result already exists for this child")
        kind, expected, *witnesses = self.return_checkpoint
        if kind == "pre_admission":
            if admission_baseline is None:
                raise Incomplete("Pre-admission return requires the selected campaign's settings and USB profile baseline")
            if writes or self.journal is not None or (self.directory / "recovery.json").exists():
                raise Incomplete("Pre-admission recovery cannot accept prior writes or a settings journal")
            if witnesses:
                camera = self.directory / "camera/behavior_capture_result.json"
                if (camera.is_symlink() or digest(receipt := json.loads(camera.read_bytes())) != witnesses[0]
                        or not failed_camera_released(camera.parent, receipt)
                        or expected != shared.original or (self.directory / "http-transport.ndjson").exists()):
                    raise Incomplete("Early camera failure no longer matches the original admission")
            expected_snapshot, expected_raw = admission_baseline()
        wire = f"usb-{time.time_ns()}.ndjson"
        self.link = LoggedLink(self.args.port, self.directory / wire, shared.usb_identity)
        self.link.responsive_reads = True
        self.device = usb.Device(usb.Client(self.link))
        self.transport_phase = "return_recheck"
        try:
            current = shared.wait_ready(self.device, self.status())
            if current != expected or tuple(self.link.identity or ()) != shared.usb_identity:
                raise Incomplete("Live readback recovery did not find the same USB boundary")
            if kind == "pre_admission":
                maintenance = shared.wait_ready(self.device, self.mode("maintenance"))
                observed_snapshot = semantic_snapshot(self.http.snapshot())
                raw, _profiles = self.device.backup()
                if observed_snapshot != semantic_snapshot(expected_snapshot) or raw != expected_raw:
                    raise Incomplete("Pre-admission settings or USB profile bytes differ from the owned baseline")
                if self.status() != maintenance:
                    raise Incomplete("USB boundary changed during fresh admission readback")
                final = shared.wait_ready(self.device, self.mode("normal"))
                if (final["mode"] != "normal" or final["boot"] == current["boot"]
                        or any(final[key] != current[key] for key in ("slot", "persist", "enabled"))):
                    raise Incomplete("Pre-admission readback did not return verified NORMAL")
            else:
                saved = RecoveryJournal.load(self.directory)
                # The serial identity is a tuple in memory and a JSON array on disk.
                if digest(saved.value) != digest(self.journal.value):
                    raise Incomplete("Child recovery journal changed before its live readback")
                self.journal = saved
                self.verify_http_peer(time.monotonic() + MAINTENANCE_FAST_PROBE_SECONDS + 3)
                restored = self.read_restored_configuration()
                final = shared.wait_ready(self.device, self.status())
                if final != current:
                    raise Incomplete("USB boundary changed during restored configuration readback")
                raw = restored[1]
        finally:
            self.link.finish()
        proof = {"operation": "restore", "result": "PASS", "restoration": "verified",
                 "kind": kind, "scope": self.args.suite, "candidate": self.expected,
                 "original_result_sha256": hashlib.sha256(original).hexdigest(),
                 "usb_identity": shared.usb_identity, "usb_log": wire,
                 "initial_status": self.plan["shared_session"]["initial_status"],
                 "readback_start": current, "final_status": final,
                 "usb_profiles_sha256": hashlib.sha256(raw).hexdigest()}
        if kind == "post_restore":
            proof["durable_return"] = self.record_shared_return(restored, *witnesses, final)
            proof["journal_sha256"] = hashlib.sha256(self.journal.path.read_bytes()).hexdigest()
        else:
            proof["maintenance_status"] = maintenance
            proof["settings_sha256"] = digest(observed_snapshot)
            if witnesses:
                proof["camera_failure_sha256"] = witnesses[0]
        atomic_json(self.directory / name, proof)
        return json.loads((self.directory / name).read_bytes())

    def restore(self):
        if self.journal is None:
            return "not_needed"
        self.transport_phase = "restore"
        progress("restoring and checking the original configuration")
        if "interrupted_return" in self.journal.value:
            return self.verify_interrupted_return()
        android_error = None
        if any((self.directory / name).exists() for name in
               ("jbv1-android-recovery.json", "jbv1-android-awake.json", "jbv1-settings-recovery.json",
                "jbv1-programming-recovery.json", "jbv1-sweeps-recovery.json", "jbv1-profiles-recovery.json", "jbv1-quiet-recovery.json", "jbv1-background-recovery.json",
                "jbv1-alerts-recovery.json", "jbv1-live-interruption-recovery.json", "jbv1-live-interruption-startup.json",
                "jbv1-sweep-write-recovery.json", "jbv1-dut-reset-recovery.json",
                "jbv1-dut-reset-startup.json", "jbv1-multiple-alerts-recovery.json",
                "jbv1-dark-display-recovery.json", "jbv1-dark-display-startup.json")):
            try:
                from jbv1 import restore_android
                restore_android(self)
            except BaseException as exc:
                # Android and DUT recovery are independent. An app failure must
                # never prevent restoration of the admitted physical device.
                android_error = exc
        replay_address = getattr(self.args, "replay_address", None)
        replay_peer = getattr(self.args, "replay_peer", None)
        if replay_peer is not None:
            replay_address = replay_peer.address
            # Interrupted captures can have a launch intent but no final result.
            # Display replays live directly in the case, audio and JBV1 one level deeper.
            launched = any(path.is_file() for pattern in ("*/launch-intent.json", "*/replay/launch-intent.json")
                           for path in self.directory.glob(pattern))
        else:
            launched = (self.directory / "jbv1/replay/behavior_replay_result.json").is_file()
        previous = self.status() if replay_address and launched else {}
        self.mode("maintenance")
        if previous.get("mode") == "normal":
            # Read the last normal boot's capture before any restoration reboot.
            # The final settings comparison still decides whether any drift remains.
            try:
                captured = self.http.request("/api/v1/current")
                atomic_json(self.directory / f"replay-target-{previous['boot']}.json", captured)
                if captured.get("address") == replay_address:
                    self.journal.admit_replay_target(captured, previous["boot"])
            except (Incomplete, OSError, ValueError) as exc:
                progress(f"Replay identity could not be confirmed: {exc}")
        self.http.request("/api/display/preview/clear", {})
        # One authoritative read follows each recovery write; a lost response
        # never causes a second mutation. Preserve third-party edits.
        audio = self.http.request("/api/audio/settings")
        patch = self.journal.audio_restore_patch(audio)
        if patch:
            self.recovery_write("audio", "/api/audio/settings", patch)
            if self.http.request("/api/audio/settings") != {**audio, **patch}:
                raise Incomplete("Original audio fields could not be restored")
        slots = self.http.request("/api/autopush/slots")
        patch = self.journal.autopush_restore(slots)
        if patch:
            self.recovery_write("autopush", "/api/autopush/activate", patch)
            if self.http.request("/api/autopush/slots") != {**slots, "enabled": patch["enable"]}:
                raise Incomplete("Original AutoPush enable state could not be restored")
        if self.journal.value.get("profile_intents"):
            snapshot = self.http.snapshot()
            documents = self.full_profiles(snapshot)
            name = self.journal.owned_profile(documents, snapshot["slots"])
            if name is not None:
                if self.journal.value["profile_intents"][-1]["action"] == "delete":
                    raise Incomplete("A prior profile deletion is unresolved; refusing another delete")
                self.journal.profile_intent("delete", documents[name], None)
                self.recovery_write("profile-delete", "/api/v1/profile/delete", {"name": name})
                try:
                    self.http.wait_profile_readable(name)
                except DeviceHttpError as exc:
                    if exc.status != 404:
                        raise
                else:
                    raise Incomplete("Owned temporary profile deletion could not be verified")
        current = self.http.display()
        patch = self.journal.display_restore_patch(current)
        if patch:
            # Recovery uses a narrow saved-field write, independent of browser health.
            self.recovery_write("display", "/api/display/settings", patch)
            expected = {**current, **patch}
            if self.http.display() != expected:
                raise Incomplete("Original display fields could not be restored")
        slots = self.http.request("/api/autopush/slots")
        for slot, value in self.journal.persistence_restore(slots):
            self.set_persistence(slot, slots, value)
            slots = self.http.request("/api/autopush/slots")
        self.http.request("/api/display/preview/clear", {})
        if replay_peer is not None:
            replay_peer.restore(self)
        # A completed test boot can itself prove durability only when this
        # child performed no persistent mutation at all. Every other child
        # retains the explicit post-restoration normal reboot.
        shared = getattr(self.args, "shared_session", None)
        no_writes = not self.http_mutations and not any(self.journal.value.get(key) for key in (
            "display_intents", "persistence_intents", "audio_intents", "autopush_intents", "profile_intents"))
        witness = self._last_normal_status
        baseline_status = self.plan.get("baseline_status", {})
        reuse_test_boot = (shared is not None and self.args.suite in (
            "jbv1-programming", "jbv1-sweep-writes", "jbv1-dut-reset", "jbv1-dark-display")
            and no_writes and witness is not None and witness.get("driveReady") is True
            and witness.get("busy") is False and type(witness.get("boot")) is int
            and witness["boot"] != baseline_status.get("boot"))
        if not reuse_test_boot:
            baseline_status = self.status()
            if shared is not None and baseline_status["mode"] != "maintenance":
                raise Incomplete("Durable recovery requires its observed maintenance starting state")
            witness = self.mode("normal")
            if shared is not None:
                witness = shared.wait_ready(self.device, witness)
            try:
                maintenance = self.mode("maintenance")
            except MaintenanceReadbackInterrupted as exc:
                if (shared is not None and self.args.suite == "k-volume" and android_error is None
                        and self.journal.value["shared_session"]["admission"] == "fresh"
                        and self.http_mutations and all(write["outcome"] == "responded"
                            and write["response"].get("success") is True for write in self.http_mutations)):
                    writes = (self.directory / "http-mutations.json").read_bytes()
                    if json.loads(writes) == self.http_mutations:
                        self.journal.save(interrupted_return=dict(normal=witness, maintenance=exc.status,
                            http_mutations_sha256=hashlib.sha256(writes).hexdigest()))
                raise
        self.transport_phase = "return_readback"
        try:
            restored = self.read_restored_configuration()
        except Exception as error:
            if (shared is not None and not reuse_test_boot and android_error is None
                    and self.args.suite not in JBV1_SUITES and recoverable_readback(error)):
                self.return_checkpoint = ("post_restore", maintenance, baseline_status, witness)
            raise
        after, raw, profiles, documents, metadata = restored
        final = self.mode("maintenance" if shared is not None else self.journal.value["identity"]["mode"])
        if android_error is not None:
            raise Incomplete("Android restoration could not be verified: " + str(android_error)) from android_error
        if shared is not None:
            final = shared.wait_ready(self.device, final)
            durable_return = self.record_shared_return(restored, baseline_status, witness, final,
                                                       reused_test_boot=reuse_test_boot)
        else:
            self.journal.save(restoration="verified", stage="restored", final_status=final, runtime_metadata=metadata)
        if shared is not None:
            self.plan["durable_return"] = durable_return
            atomic_json(self.directory / "observations.json", self.plan)
        return "verified"

    def execute(self):
        requested = getattr(self.args, "jbv1_version", None)
        if not requested:
            return self._execute()
        from jbv1 import SELECTED_APP_BUILD, SUPPORTED_CORE_PACKAGES
        build = next(pair for pair in SUPPORTED_CORE_PACKAGES if pair[0] == requested)
        token = SELECTED_APP_BUILD.set(build)
        try:
            return self._execute()
        finally:
            SELECTED_APP_BUILD.reset(token)

    def _execute(self):
        completed, error, restoration = False, None, "not_needed"
        restoration_attempted = False
        browser_shutdown_confirmed = True
        initial_status = None
        camera_failure = None
        cleanup_errors = []
        shared = getattr(self.args, "shared_session", None)
        deferred = getattr(self.args, "finalizer", None) is not None
        needs_camera = ((self.args.suite in VISUAL_SUITES or self.args.suite in (*AUDIO_SUITES, "warning", *JBV1_SUITES))
            and self.args.suite not in ("jbv1-settings", "jbv1-programming", "jbv1-sweeps", "jbv1-profiles", "jbv1-quiet-handoff", "jbv1-sweep-writes"))

        def cleanup(name, action):
            try:
                return action()
            except BaseException as exc:
                cleanup_errors.append(f"{name}: {type(exc).__name__}: {exc}")
                progress(name + " incomplete; continuing independent recovery")
                return None

        def restore_once():
            nonlocal restoration_attempted, restoration, error
            if restoration_attempted:
                if restoration != "verified":
                    restoration = "unverified"
                return
            restoration_attempted = True
            if self.journal:
                try:
                    if not browser_shutdown_confirmed:
                        raise Incomplete("Profile browser shutdown is unconfirmed; close its process before recovery")
                    self.device.client.attempts = 3
                    restoration = self.restore()
                except BaseException as exc:
                    restoration = "unverified"
                    cleanup("recovery record", lambda message=str(exc): self.journal.save(
                        restoration=restoration, restoration_error=message))
                    error = error or "Restoration could not be verified: " + str(exc)
                    progress("restoration incomplete; saved recovery record retained")
            elif initial_status is not None:
                # Snapshot admission failed before writes. Still restore the
                # mode changed while attempting that read-only admission.
                returned = cleanup("original mode", lambda: self.mode(initial_status["mode"]))
                if (camera_failure is not None and returned == initial_status == shared.original
                        and tuple(self.link.identity or ()) == shared.usb_identity):
                    self.return_checkpoint = ("pre_admission", returned, camera_failure)
                    restoration = "unverified"
                elif self.return_checkpoint is not None:
                    if returned is not None and returned["mode"] == "normal":
                        self.return_checkpoint = ("pre_admission", returned)
                        restoration = "unverified"
                    else:
                        self.return_checkpoint = None

        try:
            current = self.initial_status()
            initial_status = current
            if shared is not None:
                shared.attach(self, current)
                # Warning registers the idle panel on the Drive boot used for
                # replay. Admission and settings setup need no camera recording.
                if needs_camera and current["mode"] == "normal" and self.args.suite != "warning":
                    self.wait(2)
                    self.camera = CaptureSession(self.directory / "camera")
                    try:
                        self.camera.start()
                    except CaptureError:
                        # Camera setup can fail before the very first settings read.
                        # Keep the failed acquisition and require an independent return.
                        receipt = getattr(self.camera, "result", None)
                        if (self.args.suite == "k-volume" and self.args.evidence_only
                                and self.plan["shared_session"]["admission"] == "fresh"
                                and self.journal is None and not self.http_mutations
                                and self.replay is None and self.browser is None
                                and failed_camera_released(self.directory / "camera", receipt)):
                            camera_failure = digest(receipt)
                        raise
            if self.journal:
                restoration_attempted = True
                restoration = self.restore()
                completed = True
                self.checks.append({"result": "PASS", "check": "restoration"})
            else:
                self.transport_phase = "admission"
                maintenance = self.mode("maintenance")
                self.plan["baseline_status"] = deepcopy(maintenance)
                cached = shared.baseline(self, maintenance) if shared is not None else None
                if cached is None:
                    try:
                        baseline = self.http.snapshot()
                    except Exception as error:
                        if (shared is not None and initial_status["mode"] == "normal"
                                and self.args.suite not in JBV1_SUITES and recoverable_readback(error)):
                            self.return_checkpoint = ("pre_admission", None)
                        raise
                    raw, profiles = self.device.backup()
                    admission = shared.admission_return if shared is not None else None
                    if admission is not None and (digest(semantic_snapshot(baseline)) != admission["settings_sha256"]
                            or hashlib.sha256(raw).hexdigest() != admission["usb_profiles_sha256"]):
                        raise Incomplete("Settings or USB profiles changed before the next admitted case")
                    documents = self.full_profiles(baseline) if self.args.suite in ("profiles", "acceptance") else None
                else:
                    baseline, raw, profiles = cached["snapshot"], cached["raw"], cached["profiles"]
                    documents = cached["documents"]
                    if self.args.suite in ("profiles", "acceptance") and documents is None:
                        documents = self.full_profiles(baseline)
                    elif self.args.suite not in ("profiles", "acceptance"):
                        documents = None
                if getattr(self.args, "campaign_baseline", None):
                    prior = RecoveryJournal.load(self.args.campaign_baseline)
                    drift, _ = prior.restoration_differences(baseline)
                    drift.extend(prior.usb_differences(raw, profiles))
                    if "profile_documents" in prior.value and prior.value["profile_documents"] != documents:
                        drift.append("profile_documents")
                    if drift:
                        raise Incomplete("Configuration changed between cycles: " + ", ".join(drift))
                if getattr(self.args, "replay_peer", None) is not None:
                    self.args.replay_peer.admit(baseline)
                self.journal = RecoveryJournal.create(self.directory, current, baseline, profiles,
                                                      self.link.identity, connection=self.connection,
                                                      profile_documents=documents, raw_profiles=raw)
                if shared is not None:
                    self.journal.save(shared_session=deepcopy(self.plan["shared_session"]))
                    # A pre-admission normal boot cannot prove the newly
                    # captured baseline durable. Only later observations count.
                    self._last_normal_status = None
                self.transport_phase = "capture"
                if needs_camera and self.camera is None:
                    if shared is not None and self.args.suite in IDLE_CAMERA_RECIPE_SUITES:
                        self.camera = IdleCameraAdmission(self.directory / "camera")
                    else:
                        self.mode("normal")
                        self.wait(2)
                        self.camera = CaptureSession(self.directory / "camera")
                        self.camera.start()
                        self.mode("maintenance")
                if self.args.suite not in (*JBV1_SUITES, "laser-count"):
                    self.browser_open()
                if self.args.suite in ("profiles", "acceptance"):
                    self.profiles()
                share_boots = shared is not None and self.args.suite == "acceptance"
                if self.args.suite in ("all", "colors", "acceptance") and not share_boots:
                    self.colors()
                if self.args.suite in ("all", "clearance", "acceptance"):
                    self.clearance()
                if self.args.suite == "laser-count":
                    self.plan.update(laser_count_firmware=self.args.laser_count_identity, microphone=self.args.microphone)
                    if getattr(self.args, "laser_mixed_only", False):
                        self.plan["laser_mixed_only"] = True
                    atomic_json(self.directory / "observations.json", self.plan)
                if self.args.suite in (*AUDIO_SUITES, "laser-count"):
                    from behavior_audio_runner import run_audio_cases
                    self.checks.extend(run_audio_cases(self, palette_trials=self.colors) if share_boots else run_audio_cases(self))
                if self.args.suite == "warning":
                    self.warning()
                if self.args.suite in ("jbv1", "jbv1-controls", "jbv1-soft-mute"):
                    from jbv1 import run_round_trip
                    self.checks.extend(run_round_trip(self))
                if self.args.suite == "jbv1-quiet-handoff":
                    from jbv1_quiet import run_quiet
                    self.checks.extend(run_quiet(self))
                if self.args.suite == "jbv1-background":
                    from jbv1_background import run_background
                    self.checks.extend(run_background(self))
                if self.args.suite == "jbv1-alerts":
                    from jbv1_alerts import run_alert_matrix
                    self.checks.extend(run_alert_matrix(self))
                if self.args.suite == "jbv1-live-interruption":
                    from jbv1_live_interruption import run_interruption
                    self.checks.extend(run_interruption(self))
                if self.args.suite == "jbv1-dark-display":
                    from jbv1_dark_display import run_dark
                    self.checks.extend(run_dark(self))
                if self.args.suite == "jbv1-dut-reset":
                    from jbv1_dut_reset import run_reset
                    self.checks.extend(run_reset(self))
                if self.args.suite == "jbv1-multiple-alerts":
                    from jbv1_multiple_alerts import run_multiple_alerts
                    self.checks.extend(run_multiple_alerts(self))
                if self.args.suite == "jbv1-timing":
                    from jbv1 import run_timing_train
                    self.checks.extend(run_timing_train(self))
                if self.args.suite == "jbv1-settings":
                    from jbv1_preferences import run_preferences
                    self.checks.extend(run_preferences(self))
                if self.args.suite == "jbv1-programming":
                    from jbv1_programming import run_programming
                    self.checks.extend(run_programming(self))
                if self.args.suite == "jbv1-profiles":
                    from jbv1_profiles import run_profiles
                    self.checks.extend(run_profiles(self))
                if self.args.suite == "jbv1-sweep-writes":
                    from jbv1_sweep_write_recipe import run_sweep_writes
                    self.checks.extend(run_sweep_writes(self))
                if self.args.suite == "jbv1-sweeps":
                    from jbv1_sweeps import run_sweeps
                    self.checks.extend(run_sweeps(self))
                if isinstance(self.camera, IdleCameraAdmission):
                    raise Incomplete("Selected camera case did not perform its idle registration before completion")
                completed = True
        except BaseException as exc:
            error = f"{type(exc).__name__}: {exc}"
            if isinstance(exc, BehaviorFailure):
                self.checks.append({"result": "FAIL", "check": "device_behavior", "reason": str(exc)})
            progress(error)
        finally:
            self.check_cancelled = None
            if self.replay:
                cleanup("replay shutdown", lambda: self.replay.finish(False))
                self.replay = None
            if self.browser:
                previous_errors = len(cleanup_errors)
                cleanup("browser shutdown", lambda: self.browser.__exit__(None, None, None))
                if len(cleanup_errors) != previous_errors and self.args.suite in ("profiles", *AUDIO_SUITES):
                    browser_shutdown_confirmed = False
            if self.camera:
                if deferred:
                    if not self.capture_finished:
                        cleanup("camera release", lambda: self.camera.release(completed, after_recording=restore_once))
                else:
                    capture = cleanup("camera shutdown", lambda: self.camera.finish(
                        completed, after_recording=restore_once)) or {}
                    self.plan["capture_completed"] = capture.get("result") == "CAPTURED" and completed
                    if capture.get("result") != "CAPTURED":
                        error = error or camera_failure_detail(capture)
                self.capture_finished = True
                cleanup("capture record", lambda: atomic_json(self.directory / "observations.json", self.plan))
            # Covers failed admission and a recorder failure before the hook.
            # The callback and fallback share one attempt, never two writes.
            restore_once()
            cleanup("USB shutdown", self.link.finish)
        if cleanup_errors:
            error = error or "Cleanup could not be fully verified"
        hardware_safe = restoration == "verified" and not cleanup_errors
        if shared is not None and not hardware_safe:
            shared.fail(error or "Child hardware restoration was not verified", self.directory)
        if (deferred and hardware_safe and completed and error is None
                and not any(row.get("result") == "FAIL" for row in self.checks)):
            return self.args.finalizer.submit(copy_context().run, self.finish_files, completed, error, restoration, cleanup_errors, True)
        result = self.finish_files(completed, error, restoration, cleanup_errors, deferred)
        if (shared is not None and error and not cleanup_errors and self.args.evidence_only
                and self.return_checkpoint is not None and shared.pending_child == self.directory
                and result["result"] == "INCOMPLETE" and restoration == "unverified"):
            shared.pending_readback = self
        return result

    def finish_files(self, completed, error, restoration, cleanup_errors, finalize_camera=False):
        """Only retained files and analyses are accessed beyond hardware release."""
        if finalize_camera and self.camera is not None:
            try:
                capture = self.camera.finalize()
                self.plan["capture_completed"] = capture.get("result") == "CAPTURED" and completed
                if capture.get("result") != "CAPTURED":
                    error = error or camera_failure_detail(capture)
            except Exception as exc:
                self.plan["capture_completed"] = False
                error = error or f"Camera file finalization incomplete: {exc}"
            atomic_json(self.directory / "observations.json", self.plan)
        evidence_only = getattr(self.args, "evidence_only", False) or (self.args.command == "run" and self.args.suite in (*AUDIO_SUITES, "laser-count"))
        grade = self.args.command == "run" and not evidence_only
        if grade and completed and self.plan["capture_completed"]:
            try:
                if self.args.suite in VISUAL_SUITES:
                    analyze(self.directory, tolerance=self.args.tolerance, checks=self.checks)
                if self.args.suite == "warning":
                    self.checks.extend(analyze_warning(self.directory, tolerance=self.args.tolerance))
                if self.args.suite in ("jbv1", "jbv1-controls", "jbv1-soft-mute"):
                    from jbv1 import analyze_round_trip
                    self.checks.extend(analyze_round_trip(self.directory))
                    if self.args.suite in ("jbv1-controls","jbv1-soft-mute"):
                        from jbv1_soft_mute import analyze_soft_mute
                        self.checks.append(analyze_soft_mute(self.directory))
                if self.args.suite == "jbv1-background":
                    from jbv1_background import analyze_background
                    self.checks.extend(analyze_background(self.directory))
                if self.args.suite == "jbv1-alerts":
                    from jbv1_alerts import analyze_alert_matrix
                    self.checks.extend(analyze_alert_matrix(self.directory))
                if self.args.suite == "jbv1-live-interruption":
                    from jbv1_live_interruption import analyze_interruption
                    self.checks.extend(analyze_interruption(self.directory))
                if self.args.suite == "jbv1-dark-display":
                    from jbv1_dark_display import analyze as analyze_dark
                    self.checks.extend(analyze_dark(self.directory))
                if self.args.suite == "jbv1-dut-reset":
                    from jbv1_dut_reset import analyze_reset
                    self.checks.extend(analyze_reset(self.directory))
                if self.args.suite == "jbv1-multiple-alerts":
                    from jbv1_multiple_alerts import analyze_multiple_alerts
                    self.checks.extend(analyze_multiple_alerts(self.directory))
                if self.args.suite == "jbv1-timing":
                    from jbv1 import analyze_timing_train
                    self.checks.extend(analyze_timing_train(self.directory))
            except Exception as exc:
                error = error or f"Visual analysis incomplete: {exc}"
        if grade:
            expected = selected_required_checks(self.args)
            names = [row.get("check") for row in self.checks if row.get("check") in expected]
            if set(names) != expected or len(names) != len(expected):
                error = error or "The selected suite's complete, unique checks are required"
        if evidence_only:
            # Live readbacks can govern the next safe action. They cannot
            # decide the product outcome for an independent review.
            captured = (completed and not error and not cleanup_errors and restoration == "verified"
                        and (self.camera is None or self.plan["capture_completed"]))
            result = "CAPTURED" if captured else "INCOMPLETE"
        else:
            result = result_status(self.checks, completed=completed, restoration=restoration, error=error)
        report = {"operation": self.args.command, "result": result,
                  "candidate": self.expected, "collection_completed": completed,
                  "restoration": restoration, "error": error, "checks": self.checks,
                  "cleanup_errors": cleanup_errors,
                  "firmware_changed": False, "no_device_receipt_latency_claim": True}
        if self.args.command == "run":
            report["scope"] = self.args.suite
            if evidence_only:
                report["product_review"] = "PENDING"
            else:
                report["required_checks"] = sorted(selected_required_checks(self.args))
            report["full_hardware_coverage"] = False
            report["not_exercised"] = ["physical_touch_and_boot_actuation", "power_supply_faults",
                                       "real_v1_apply", "physical_alp_gps_obd_transports"]
        # A successful recovery does not turn an earlier failed or incomplete
        # qualification into a pass. Keep its summary at the original path.
        result_name = "restoration-result" if self.args.command == "restore" else "result"
        atomic_json(self.directory / f"{result_name}-{time.time_ns()}.json", report)
        atomic_json(self.directory / f"{result_name}.json", report)
        return report


def validate_plan(plan: dict) -> None:
    if plan.get("schema") != 1 or plan.get("suite") not in VISUAL_SUITES:
        raise Incomplete("Unsupported observation plan")
    expected_previews = ({name + suffix for name in ("custom_a", "custom_b", "band_colors")
                          for suffix in ("_saved", "_rebooted")}
                         if plan["suite"] in ("all", "colors", "acceptance") else set())
    previews = plan.get("previews", [])
    if (len(previews) != len(expected_previews)
            or {row.get("label") for row in previews} != expected_previews):
        raise Incomplete("The selected suite's complete preview coverage is required")
    for row in previews:
        if (not 0 <= row["request_after_ns"] - row["request_before_ns"] <= 500_000_000
                or row["ended_ns"] - row["request_after_ns"] < 38_000_000_000):
            raise Incomplete("Preview timing does not cover the declared observations")
    expected_replays = ({f"{scenario}-{persist}" for scenario in ("persistence", "clearance")
                         for persist in (0, 3)} if plan["suite"] in ("all", "clearance", "acceptance") else set())
    replays = plan.get("replays", [])
    if (len(replays) != len(expected_replays)
            or {row.get("name") for row in replays} != expected_replays):
        raise Incomplete("The selected suite's complete replay coverage is required")
    for row in replays:
        if (row["scenario"] not in ("persistence", "clearance")
                or row["persistence_s"] not in (0, 3)
                or row["name"] != f"{row['scenario']}-{row['persistence_s']}"
                or row["result_file"] != row["name"] + "/behavior_replay_result.json"
                or len(row["tails"]) != (2 if row["scenario"] == "clearance" else 1)):
            raise Incomplete("Invalid replay coverage record")


def warning_evidence(directory: Path, plan: dict) -> dict:
    """Bind the quiet optical window to one preserved normal-mode replay."""
    if plan.get("suite") != "warning" or plan.get("capture_completed") is not True:
        raise Incomplete("Warning analysis requires its complete camera plan")
    proof = plan["warning"]
    before = proof["normal_before"]
    if (before != proof["normal_after"] or before["mode"] != "normal" or before["persist"] != 0
            or before["enabled"] is not False or before["git"] != plan["identity"]["git"]
            or before["image"] != plan["identity"]["image"]):
        raise Incomplete("Warning phase boot or firmware identity differs")
    names = {"warning/warning-input.json", "warning/replay_scenario.json",
             "warning/behavior_replay_result.json", "warning/launch-intent.json",
             f"replay-target-{before['boot']}.json"}
    if set(proof["artifacts"]) != names or proof["target_file"] not in names:
        raise Incomplete("Warning artifact inventory differs")
    for name, expected in proof["artifacts"].items():
        path = directory / name
        if path.is_symlink() or path.parent.is_symlink() or hashlib.sha256(path.read_bytes()).hexdigest() != expected:
            raise Incomplete("Warning evidence hash mismatch")
    read = lambda name: json.loads((directory / name).read_text())
    if read("warning/warning-input.json") != warning_scenario():
        raise Incomplete("Warning scenario differs from the fixed regression")
    command = read("warning/launch-intent.json")["command"]
    if ("bench" not in command or "--paused" not in command or "--owner-pid" not in command
            or "--quiet-after-complete" not in command or "--idle-lead" not in command
            or command[command.index("--idle-lead") + 1] != "3" or "--volume" not in command
            or command[command.index("--volume") + 1] != "0,0"):
        raise Incomplete("Warning replay launch lacks its pinned idle/volume contract")
    target = read(proof["target_file"])
    provenance, admitted = target.get("provenance", {}), proof["admitted_target"]
    if (target.get("available") is not True or provenance.get("captureTimedOut") is not False
            or provenance.get("capturedBootId") != before["boot"] or admitted.get("captured_boot") != before["boot"]
            or provenance.get("sessionGeneration") != admitted.get("session_generation")
            or type(admitted.get("session_generation")) is not int or admitted["session_generation"] <= 0
            or target.get("address") != admitted.get("address")
            or not re.fullmatch(r"[0-9A-F]{2}(?::[0-9A-F]{2}){5}", admitted.get("address", ""))):
        raise Incomplete("Warning capture is not bound to the replay boot/session")
    if (proof["audio"].get("voiceVolume") != 0 or proof["audio"].get("speedMuteEnabled") is not False
            or proof["audio"].get("stealthEnabled") is not False or proof["slots"]["enabled"] is not False
            or proof["slots"]["slots"][proof["slots"]["activeSlot"]]["alertPersist"] != 0):
        raise Incomplete("Warning fixture configuration differs")
    replay = read("warning/behavior_replay_result.json")
    delivery = verified_replay_delivery(replay, directory / "warning/replay_scenario.json")
    if delivery["completed_runs"] != 1 or delivery["requested_stimuli"] != 28:
        raise Incomplete("Warning encounter is incomplete")
    resolved = read("warning/replay_scenario.json")
    for index, row in enumerate(resolved["samples"]):
        alerts = row.get("alerts", [])
        if (row.get("offsetSeconds") != index / 3 or row.get("muted") is not False or len(alerts) != 1
                or any(alerts[0].get(key) != value for key, value in
                       {"frequencyMHz": 24150, "band": "k", "bandMask": 4, "strength": 6, "direction": "FRONT",
                        "priority": True, "junk": False}.items())):
            raise Incomplete("Warning resolved stimulus differs")
    events, idle, tail = replay["events"], proof["idle"], proof["tail"]
    volumes = []
    for event in events:
        if event.get("state") != "notification_accepted" or event.get("characteristic") != "B2CE":
            continue
        raw = bytes.fromhex(event.get("payloadHex", ""))
        if len(raw) >= 4 and raw[3] == 0x31:
            if (len(raw) != 15 or raw[:5] != bytes.fromhex("AAD8EA3109") or raw[-1] != 0xAB
                    or raw[-2] != sum(raw[:-2]) % 256 or raw[12] != 0):
                raise Incomplete("Warning display volume differs from zero")
            volumes.append(event["hostMonotonicNs"])
    replies = accepted_capture_replies([row for row in events if row.get("hostMonotonicNs", idle["idle_started_ns"] + 1)
                                      <= idle["idle_started_ns"]], 0)
    if (not volumes or replies is None or replies != idle.get("capture_replies")
            or not any(is_idle_notification(row) and row["hostMonotonicNs"] <= idle["idle_started_ns"] for row in events)
            or idle["release_before_ns"] - idle["idle_started_ns"] < 7_000_000_000
            or not idle["release_before_ns"] <= idle["release_after_ns"] < min(volumes) + 14_000_000_000
            or idle["release_after_ns"] > min(row["requestedHostMonotonicNs"] for row in events
                                              if row.get("state") == "stimulus_requested")):
        raise Incomplete("Warning zero-volume and idle readiness evidence is incomplete")
    bundle = terminal_clear_bundle(events)
    if (bundle is None or bundle[0]["hostMonotonicNs"] != tail["clear_accepted_ns"]
            or bundle[1]["hostMonotonicNs"] != tail["idle_accepted_ns"]
            or tail["observed_until_ns"] - tail["idle_accepted_ns"] < 30_000_000_000
            or tail.get("later_accepted_notifications") != 0
            or any(row.get("state") == "notification_accepted" or
                   (row.get("state") == "session_transport" and row.get("active") is False
                    and row.get("observerHostMonotonicNs", 0) < tail["observed_until_ns"])
                   for row in events[events.index(bundle[1]) + 1:])):
        raise Incomplete("Warning observation was not connected packet silence")
    return {**proof, "first_zero_ns": min(volumes),
            "expected_onset_ns": max(min(volumes) + 15_000_000_000, tail["clear_accepted_ns"])}


def _warning_native_frames(frames: RecordedFrames, target_ns: int) -> list[dict]:
    """Decode every retained source frame in the bounded transition neighborhood."""
    first = bisect_left(frames.host, target_ns - 25_000_000)
    stop = bisect_right(frames.host, target_ns + 25_000_000)
    indices = list(range(first, stop))
    if not indices or target_ns not in frames.host[first:stop]:
        raise CaptureError("Original unreadable warning frame is missing")
    for previous, index in zip(indices, indices[1:]):
        if (frames.rows[index]["frame_seq"] != frames.rows[previous]["frame_seq"] + 1
                or frames.host[index] <= frames.host[previous]):
            raise CaptureError("Native warning frame coverage is missing or unordered")
    result = []
    for index in indices:
        actual_pts, rgb = frames.decoder(frames.video, frames.pts[index])
        if not abs(actual_pts - frames.pts[index]) <= .00001:
            raise CaptureError("Warning transition decoder did not return the exact source frame")
        result.append({"time_s": frames.host[index] / 1e9,
                       "host_capture_ns": frames.host[index], "video_pts_seconds": actual_pts,
                       "frame_seq": frames.rows[index]["frame_seq"],
                       "source_frame": dict(frames.rows[index]), "rgb": rgb})
    return result


def analyze_warning(directory: Path, *, tolerance: float = .35, output_directory: Path | None = None) -> list[dict]:
    from behavior_visual import observe_warning_frame, evaluate_warning, evaluate_warning_transition
    plan = json.loads((directory / "observations.json").read_text())
    if tolerance != plan.get("timing_tolerance_s"):
        raise Incomplete("Warning analysis cannot change its declared tolerance")
    proof = warning_evidence(directory, plan)
    frames = RecordedFrames(directory / "camera")
    def observations(start, end):
        return [{"time_s": row["host_monotonic_ns"] / 1e9,
                 "video_pts_seconds": row["video_pts_seconds"],
                 **observe_warning_frame(row["rgb"], frames.registration)}
                for row in frames.decoded_samples(round(start), round(end), step_s=.1)]
    idle = proof["idle"]
    reference = observations(idle["release_before_ns"] - 1_500_000_000, idle["release_before_ns"] - 300_000_000)
    onset = proof["expected_onset_ns"]
    clear = proof["tail"]["idle_accepted_ns"]
    live = observations(clear - 1_100_000_000, clear - 200_000_000)
    samples = observations(max(clear + 50_000_000, onset - 1_000_000_000),
                           onset + 12_500_000_000)
    checks = evaluate_warning(samples, reference, onset_s=onset / 1e9, tolerance_s=tolerance,
                              clear_idle_s=clear / 1e9, live_control=live)
    transitions = {}
    for row in samples:
        if (row.get("warning_state") != "unreadable"
                or not onset / 1e9 + tolerance <= row["time_s"] <= onset / 1e9 + 10. - tolerance):
            continue
        try:
            native = _warning_native_frames(frames, round(row["time_s"] * 1e9))
            transition = evaluate_warning_transition(native, frames.registration, reference, row["time_s"])
            transition["native_frames"] = [{key: value for key, value in item.items() if key != "rgb"}
                                            for item in native]
        except CaptureError as exc:
            transition = {"result": "INCOMPLETE", "target_s": row["time_s"], "reason": str(exc)}
        transitions[row["time_s"]] = transition
    presence_error = None
    try:
        presence = frames.warning_presence(round(onset + tolerance * 1e9),
                                           round(onset + (10. - tolerance) * 1e9))
    except CaptureError as exc:
        presence, presence_error = [], str(exc)
    checks = evaluate_warning(samples, reference, onset_s=onset / 1e9, tolerance_s=tolerance,
                              clear_idle_s=clear / 1e9, live_control=live, transitions=transitions,
                              native_presence=presence)
    output = output_directory if output_directory is not None else directory
    atomic_json(output / "warning-pixels.json", {"reference": reference, "live": live, "samples": samples})
    atomic_json(output / "warning-presence.json", {"frames": presence, "error": presence_error})
    atomic_json(output / "warning-transitions.json", {"transitions": list(transitions.values())})
    atomic_json(output / "warning-result.json", {"checks": checks, "analysis_completed": True})
    return checks


def analyze(directory: Path, *, tolerance: float = .35, checks: list[dict] | None = None) -> list[dict]:
    plan = json.loads((directory / "observations.json").read_text())
    validate_plan(plan)
    if plan.get("capture_completed") is not True:
        raise Incomplete("A complete capture is required for analysis")
    if tolerance != plan["timing_tolerance_s"]:
        raise Incomplete("Analysis cannot change the observation tolerance after acquisition")
    frames = RecordedFrames(directory / "camera")
    if checks is None:
        checks = []

    def recorded(check):
        checks.append(check)
        # Preserve earlier observed failures if a later decode is interrupted.
        atomic_json(directory / "visual-result.json", {"checks": checks, "analysis_completed": False,
                    "result": "FAIL" if any(c["result"] == "FAIL" for c in checks) else "INCOMPLETE"})

    def observations(start, end):
        decoded = frames.decoded_samples(int(start), int(end), step_s=.2,
                                        progress=lambda count, total: progress(
                                            f"decoding recorded evidence: {count}/{total}") if count % 20 == 0 else None)
        result = []
        for sample in decoded:
            observation = observe_frame(sample["rgb"], frames.registration)
            result.append({"time_s": sample["host_monotonic_ns"] / 1e9,
                           "video_pts_seconds": sample["video_pts_seconds"], **observation})
        return result

    for preview in plan["previews"]:
        progress("reading original camera frames: " + preview["label"])
        start = preview["request_after_ns"]
        observed = []
        # Stable interior windows of known unmuted steps; identities are decoded
        # from pixels and are independently required by evaluate_palette.
        for low, high in ((.65, 1.45), (10.65, 11.45), (16.65, 17.45), (36.65, 37.45)):
            observed.extend(observations(start + int(low*1e9), start + int(high*1e9)))
        result = evaluate_palette(observed,
                                  expected_frequency_colors=preview["expected_frequency_colors"],
                                  expected_bars=preview["expected_bars"])
        recorded({"check": preview["label"], **result})
        atomic_json(directory / (preview["label"] + "-pixels.json"), observed)

    idle_by_persist = {}
    for item in plan["replays"]:
        progress("reading original camera frames: " + item["name"])
        result = json.loads((directory / item["result_file"]).read_text())
        delivery = verified_replay_delivery(result, (directory / item["result_file"]).parent / "replay_scenario.json")
        atomic_json(directory / (item["name"] + "-delivery.json"), delivery)
        phases = {row["phase"]: row for row in delivery["phase_intervals"]}
        persist = item["persistence_s"]
        if item["scenario"] == "persistence":
            phase = phases["persistence_initial_idle"]
            idle = observations(phase["start_ns"] + 2_000_000_000, phase["start_ns"] + 3_000_000_000)
            idle_by_persist[persist] = idle
            primary_only = phases["persistence_live_preemption"]
            empty = observations(primary_only["start_ns"] + 4_000_000_000,
                                 primary_only["start_ns"] + 5_000_000_000)
            if persist == 3:
                release = phases["persistence_preemption_release"]["start_ns"] / 1e9
                new_alert = primary_only["start_ns"] / 1e9
                takeover = observations(release*1e9, (new_alert+1.3)*1e9)
                check = evaluate_takeover(takeover, new_alert_time_s=new_alert,
                                          release_time_s=release, persistence_s=persist,
                                          tolerance_s=tolerance)
                recorded({"check": item["name"] + "_fresh_takeover", **check})
                atomic_json(directory / (item["name"] + "-takeover-pixels.json"), takeover)
            released = phases["persistence_secondary_release"]["start_ns"] / 1e9
            observed = observations((released - 1.2)*1e9, (released + persist + 1.7)*1e9)
            check = evaluate_card_clearance(observed, empty, active_window=(released-1.0, released-.4),
                                            clear_time_s=released, persistence_s=persist, tolerance_s=tolerance)
            recorded({"check": item["name"] + "_secondary", "anchor": "host_notification_acceptance", **check})
            atomic_json(directory / (item["name"] + "-pixels.json"), {"idle": idle, "empty_card": empty, "samples": observed})
        else:
            if persist not in idle_by_persist:
                raise Incomplete("Missing independent connected-idle control")
            for index, tail in enumerate(item["tails"]):
                skew = tail.get("clear_bundle_skew_ns")
                if type(skew) is not int or not 0 <= skew <= min(tolerance, .25) * 1e9:
                    raise Incomplete("Complete clear bundle exceeds the declared observation allowance")
                clear = tail["clear_accepted_ns"] / 1e9
                observed = observations((clear-1.2)*1e9, (clear+persist+1.7)*1e9)
                check = evaluate_clearance(observed, idle_by_persist[persist],
                                           active_window=(clear-1., clear-.4), clear_time_s=clear,
                                           persistence_s=persist, tolerance_s=tolerance)
                recorded({"check": item["name"] + f"_primary_{index}",
                          "anchor": tail["anchor_kind"], **check})
                atomic_json(directory / (item["name"] + f"-pixels-{index}.json"), observed)
    atomic_json(directory / "visual-result.json", {"checks": checks, "analysis_completed": True,
                "result": "FAIL" if any(c["result"] == "FAIL" for c in checks) else
                          "PASS" if checks and all(c["result"] == "PASS" for c in checks) else "INCOMPLETE"})
    return checks


def run_cycles(args, directory: Path, runner_factory=Runner) -> dict:
    """Fixed complete suite cycles; never resume an interrupted mutation phase."""
    manifest = {"schema": 1, "suite": args.suite, "requested_cycles": args.cycles,
                "required_checks": sorted(selected_required_checks(args)), "cycles": [],
                "active_cycle": None, "result": "INCOMPLETE"}
    atomic_json(directory / "campaign.json", manifest)
    error = None
    try:
        for number in range(1, args.cycles + 1):
            name = f"cycle-{number:04d}"
            child = private_output(str(directory / name))
            manifest["active_cycle"] = name
            atomic_json(directory / "campaign.json", manifest)
            options = argparse.Namespace(**vars(args))
            options.campaign_baseline = str(directory / "cycle-0001") if number > 1 else None
            result = runner_factory(options, child).execute()
            if result["result"] == "PASS":
                expected = selected_required_checks(args)
                names = [row.get("check") for row in result.get("checks", [])]
                if (result.get("scope") != args.suite or set(names) != expected
                        or len(names) != len(expected)
                        or any(row.get("result") != "PASS" for row in result["checks"])):
                    raise Incomplete("Cycle claimed success without its complete unique passing checks")
            manifest["cycles"].append({"name": name, "result": result["result"],
                                       "restoration": result["restoration"]})
            atomic_json(directory / "campaign.json", manifest)
            if result["result"] != ("CAPTURED" if getattr(args, "evidence_only", False) else "PASS") or result["restoration"] != "verified":
                break
            manifest["active_cycle"] = None
            atomic_json(directory / "campaign.json", manifest)
    except BaseException as exc:
        error = f"{type(exc).__name__}: {exc}"
    rows = manifest["cycles"]
    manifest["result"] = ("FAIL" if any(row["result"] == "FAIL" for row in rows) else
                          "PASS" if not error and len(rows) == args.cycles and
                          all(row["result"] == "PASS" and row["restoration"] == "verified" for row in rows)
                          else "INCOMPLETE")
    if getattr(args, "evidence_only", False) and not error and len(rows) == args.cycles and all(
            row["result"] == "CAPTURED" and row["restoration"] == "verified" for row in rows):
        manifest.update(result="CAPTURED", product_review="PENDING")
    manifest["error"] = error
    manifest["full_hardware_coverage"] = False
    atomic_json(directory / "campaign.json", manifest)
    report = {**manifest, "operation": "run", "restoration":
              "verified" if rows and all(row["restoration"] == "verified" for row in rows) and not error else "unverified"}
    atomic_json(directory / "result.json", report)
    return report


def restore_campaign(args, directory: Path, runner_factory=Runner) -> dict:
    campaign = json.loads((directory / "campaign.json").read_text())
    active = campaign.get("active_cycle")
    if (campaign.get("schema") != 1 or type(campaign.get("requested_cycles")) is not int
            or not 1 <= campaign["requested_cycles"] <= 100):
        raise Incomplete("Invalid campaign recovery record")
    if active is None:
        raise Incomplete("Campaign has no interrupted cycle to restore")
    if not isinstance(active, str) or not re.fullmatch(r"cycle-[0-9]{4}", active):
        raise Incomplete("Invalid interrupted cycle identity")
    if not 1 <= int(active[6:]) <= campaign["requested_cycles"]:
        raise Incomplete("Interrupted cycle exceeds the declared campaign")
    child = private_output(str(directory / active), existing=True)
    result = runner_factory(args, child).execute()
    atomic_json(directory / "restoration-result.json", {**result, "cycle": active})
    # campaign.json/result.json remain the original qualification outcome.
    return result


def main(argv=None, *, held_lease=None, check_cancelled=None, shared_session=None, finalizer=None,
         evidence_only=False, replay_peer=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.set_defaults(replay_executable=str(ROOT / "tools/v1replay/.build/v1replay"))
    parser.add_argument("command", choices=("run", "restore", "analyze"))
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("--port")
    parser.add_argument("--git", default="")
    parser.add_argument("--image", default="")
    parser.add_argument("--laser-mixed-only", action="store_true", help="record the mixed alert and its two radar controls")
    parser.add_argument("--laser-count-firmware", type=Path, help="application binary for the focused laser-count run")
    parser.add_argument("--firmware", help="retained qualified firmware.bin with sibling identity.json")
    parser.add_argument("--release-package", type=Path, help="extracted qualified standard release")
    parser.add_argument("--candidate-manifest", help="retained artifact identity/CI manifest")
    parser.add_argument("--base-url", help="maintenance origin; restore defaults to the saved run connection")
    parser.add_argument("--ssid", help="maintenance Wi-Fi; restore defaults to the saved run connection")
    parser.add_argument("--suite", choices=("all", "colors", "clearance", "profiles", "audio", "k-volume", "laser-count", "acceptance", "warning", *JBV1_SUITES), default="all")
    from jbv1_profile_options import SELECTABLE_KEYS
    parser.add_argument("--jbv1-profile-option", choices=SELECTABLE_KEYS, action="append",
                        help="selected generated-profile checkbox for jbv1-profiles run (default: laser)")
    parser.add_argument("--detector-model", help="explicit canonical detector model or owned original_model JSON envelope for explicit-model JBV1 suites")
    from jbv1 import SUPPORTED_CORE_PACKAGES
    parser.add_argument("--jbv1-version", choices=sorted(pair[0] for pair in SUPPORTED_CORE_PACKAGES),
                        help="select the installed app build for version-bound JBV1 observations")
    parser.add_argument("--jbv1-quick-change-bands", action="store_true",
                        help="qualify X and K through Quick Change; front Laser uses the full profile editor")
    parser.add_argument("--jbv1-alert-policy", choices=("installed", "unmuted"),
                        help="test installed Silent Ride or temporarily disable its X, K and Laser switches")
    parser.add_argument("--android-serial", help="explicit ADB device identity for the JBV1 suite")
    parser.add_argument("--adb", default="adb", help="ADB executable for the selected Android device")
    parser.add_argument("--android-observation", choices=("observer", "uiautomator"), default="observer",
                        help="fresh Android hierarchy backend; observer avoids waiting for a stable alert screen")
    parser.add_argument("--android-observer-apk-sha256",
                        help="expected installed observer hash; defaults to the local built observer APK")
    parser.add_argument("--cycles", type=int, default=1, help="complete independent suite cycles, each restored before advancing")
    parser.add_argument("--microphone", help="explicit external acoustic capture input for audio/acceptance")
    parser.add_argument("--real-v1-off", action="store_true", help="attest the real detector is off for controlled emulator stimuli")
    parser.add_argument("--replay-address", help="known Bluetooth address of the controlled replay for last-connected metadata")
    parser.add_argument("--headed", action="store_true")
    parser.add_argument("--tolerance", type=float, default=.35,
                        help="predeclared optical observation allowance, not a device latency guarantee")
    args = parser.parse_args(argv)
    if evidence_only and (args.command != "run" or args.cycles != 1):
        parser.error("evidence_only requires a single run")
    args.evidence_only = evidence_only or (args.command == "run" and args.suite in (*AUDIO_SUITES, "laser-count"))
    args.check_cancelled = check_cancelled
    if shared_session is not None:
        if args.command != "run" or args.cycles != 1 or held_lease is not shared_session.lease:
            parser.error("shared_session requires one run and its existing outer DUT lease")
    elif finalizer is not None:
        parser.error("deferred finalization requires an explicit shared DUT session")
    args.shared_session = shared_session
    args.finalizer = finalizer
    if replay_peer is not None:
        if not (evidence_only and shared_session is not None and held_lease is not None and args.suite in REPLAY_SUITES
                and args.real_v1_off and args.release_package):
            parser.error("An alternate replay requires a shared, qualified capture with --real-v1-off")
        if not re.fullmatch(r"(?:[0-9A-F]{2}:){5}[0-9A-F]{2}", replay_peer.address):
            parser.error("The selected replay peer requires an uppercase Bluetooth address")
        if args.replay_address is not None and args.replay_address != replay_peer.address:
            parser.error("--replay-address differs from the selected replay peer")
        args.replay_peer = replay_peer
        args.replay_executable = str(replay_peer.executable)
    if args.replay_address and (args.command != "run" or args.suite not in JBV1_SUITES
            or not args.real_v1_off or not re.fullmatch(r"(?:[0-9A-F]{2}:){5}[0-9A-F]{2}", args.replay_address)):
        parser.error("replay-address requires a JBV1 run, --real-v1-off and an uppercase Bluetooth address")
    if args.jbv1_quick_change_bands and (args.command != "run" or args.suite != "jbv1-programming"
            or args.jbv1_version != "2026.11.30"):
        parser.error("jbv1-quick-change-bands requires a jbv1-programming run for JBV1 2026.11.30")
    if args.jbv1_alert_policy and (args.command != "run" or args.suite != "jbv1-alerts" or args.jbv1_version != "2026.11.30"):
        parser.error("jbv1-alert-policy requires a jbv1-alerts run for JBV1 2026.11.30")
    if args.jbv1_profile_option is not None:
        if args.command != "run" or args.suite != "jbv1-profiles" or len(args.jbv1_profile_option) != 1:
            parser.error("jbv1-profile-option is a single jbv1-profiles run-only selection")
        args.jbv1_profile_option = args.jbv1_profile_option[0]
    else:
        args.jbv1_profile_option = "laser"
    os.umask(0o077)
    if not .1 <= args.tolerance <= .5:
        parser.error("observation tolerance must be 0.1 through 0.5 seconds")
    if not 1 <= args.cycles <= 100:
        parser.error("cycles must be 1 through 100")
    if args.command != "run" and args.cycles != 1:
        parser.error("cycles is a run-only selection")
    if args.release_package and (args.command != "run" or args.candidate_manifest or args.firmware):
        parser.error("--release-package is a separate run-only candidate selection")
    if args.laser_mixed_only and (args.command != "run" or args.suite != "laser-count"):
        parser.error("--laser-mixed-only requires a laser-count run")
    if args.laser_count_firmware and (args.command != "run" or args.suite != "laser-count"):
        parser.error("--laser-count-firmware requires a laser-count run")
    if args.command == "run" and args.suite == "laser-count":
        if not args.laser_count_firmware or not args.microphone or not args.real_v1_off:
            parser.error("laser-count requires --laser-count-firmware, --microphone and --real-v1-off")
        from laser_count_recipe import image_identity
        args.laser_count_identity = image_identity(args.laser_count_firmware, args.git, args.image)
    if args.command == "run" and args.suite in AUDIO_SUITES:
        if not (args.release_package or args.candidate_manifest or args.firmware):
            parser.error(args.suite + " requires a retained qualified candidate manifest or firmware")
        if not args.microphone or not args.real_v1_off:
            parser.error(args.suite + " requires a named microphone and real-V1-off fixture attestation")
    if args.command == "run" and args.suite == "warning":
        if not (args.release_package or args.candidate_manifest or args.firmware) or not args.real_v1_off:
            parser.error("warning requires a retained qualified candidate and real-V1-off attestation")
    if args.command == "run" and args.suite in JBV1_SUITES and not args.android_serial:
        parser.error(args.suite + " requires an explicit --android-serial")
    if args.command == "run" and args.suite in JBV1_SUITES and args.android_observation != "observer":
        parser.error(args.suite + " requires the observer backend for explicit semantic app control")
    if args.command == "run" and args.suite in JBV1_SUITES and args.android_observation == "observer":
        if not args.android_observer_apk_sha256:
            helper = ROOT / ".artifacts/android-observer/observer.apk"
            if not helper.is_file():
                parser.error("build the Android observer helper or supply its expected APK SHA-256")
            args.android_observer_apk_sha256 = hashlib.sha256(helper.read_bytes()).hexdigest()
        if not re.fullmatch(r"[0-9a-f]{64}", args.android_observer_apk_sha256):
            parser.error("android-observer-apk-sha256 requires a lowercase SHA-256 digest")
    if args.command == "run" and args.suite in ("jbv1-profiles", "jbv1-quiet-handoff", "jbv1-background", "jbv1-alerts", "jbv1-live-interruption", "jbv1-sweep-writes", "jbv1-dut-reset", "jbv1-multiple-alerts", "jbv1-dark-display"):
        if not args.detector_model:
            parser.error(args.suite + " requires an explicit --detector-model")
        if args.suite == "jbv1-sweep-writes":
            from jbv1_sweep_write_recipe import load_detector_model
        elif args.suite == "jbv1-quiet-handoff":
            from jbv1_quiet import load_detector_model
        elif args.suite == "jbv1-background":
            from jbv1_background import load_background_model as load_detector_model
        elif args.suite == "jbv1-alerts":
            from jbv1_alerts import load_alert_model as load_detector_model
        elif args.suite == "jbv1-live-interruption":
            from jbv1_live_interruption import load_interruption_model as load_detector_model
        elif args.suite == "jbv1-dark-display":
            from jbv1_dark_display import load_dark_model as load_detector_model
        elif args.suite == "jbv1-dut-reset":
            from jbv1_dut_reset import load_reset_model as load_detector_model
        elif args.suite == "jbv1-multiple-alerts":
            from jbv1_multiple_alerts import load_multiple_model as load_detector_model
        else:
            from jbv1_profiles import load_detector_model
        try:
            admitted = load_detector_model(args.detector_model)
        except (Incomplete, ValueError, OSError) as exc:
            parser.error(str(exc))
        args.detector_model_sha256 = admitted["source"]["sha256"]
    elif args.detector_model:
        parser.error("detector-model is an explicit-model JBV1 run-only input")
    if args.command == "run" and (not re.fullmatch(r"[0-9a-f]{7,40}", args.git)
                                   or not re.fullmatch(r"[0-9a-f]{9}", args.image)):
        parser.error("run requires a pinned --git and --image identity")
    directory = private_output(args.out_dir, existing=args.command != "run")
    with (directory / ".runner.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        if args.command == "analyze":
            if (directory / "campaign.json").exists():
                raise Incomplete("Campaign reanalysis is not supported; original child qualification results remain authoritative")
            plan = json.loads((directory / "observations.json").read_text())
            if not isinstance(plan, dict):
                raise Incomplete("Recorded observations must contain a JSON object")
            if plan.get("suite") in ("audio", "k-volume", "laser-count"):
                raise Incomplete("Review the original recordings independently")
            if plan.get("suite") in ("profiles", "acceptance"):
                raise Incomplete("This command cannot requalify an acceptance/profile run")
            if plan.get("suite") in JBV1_SUITES:
                raise Incomplete("A camera-only reread cannot requalify the JBV1 app, command and restoration checks; retain the original result")
            checks = (analyze_warning(directory, tolerance=args.tolerance) if plan.get("suite") == "warning"
                      else analyze(directory, tolerance=args.tolerance))
            return 1 if any(c["result"] == "FAIL" for c in checks) else 0 if checks and all(c["result"] == "PASS" for c in checks) else 2
        if args.command == "run":
            # At the fixed 80 Mbps camera profile, the measured clearance leg
            # uses about 3.5 GB including admission. Keep the 1 GB live reserve.
            minimum_gb = {"all": 12, "colors": 7, "clearance": 5, "profiles": 1, "audio": 12, "k-volume": 8, "laser-count": 1, "acceptance": 24, "warning": 5, "jbv1": 12, "jbv1-timing": 12, "jbv1-settings": 1, "jbv1-controls": 16, "jbv1-soft-mute": 12, "jbv1-programming": 1, "jbv1-sweeps": 1, "jbv1-profiles": 1, "jbv1-quiet-handoff": 1, "jbv1-background": 12, "jbv1-alerts": 12, "jbv1-live-interruption": 12, "jbv1-sweep-writes": 1, "jbv1-dut-reset": 12, "jbv1-multiple-alerts": 12, "jbv1-dark-display": 12}[args.suite]
            require_space(directory, minimum_gb * args.cycles * 1_000_000_000)
            if args.suite in REPLAY_SUITES and not Path(args.replay_executable).is_file():
                raise Incomplete("Build the existing v1replay host tool before running")
            if args.release_package or args.candidate_manifest or args.firmware:
                qualify_candidate(args, directory)
            if args.suite in (*AUDIO_SUITES, "laser-count"):
                from behavior_audio import prepare_microphone_recorder
                prepare_microphone_recorder()
        def stop(_signal, _frame):
            raise KeyboardInterrupt("Interrupted; restoring owned settings")
        previous_sigterm = signal.signal(signal.SIGTERM, stop)
        try:
            if held_lease is not None and held_lease.fd is None:
                raise Incomplete("Release qualification lost its DUT lease")
            with (nullcontext(held_lease) if held_lease is not None else DutLease()):
                if args.command == "restore" and (directory / "campaign.json").exists():
                    result = restore_campaign(args, directory)
                elif args.command == "run" and args.cycles > 1:
                    result = run_cycles(args, directory)
                else:
                    result = Runner(args, directory).execute()
        finally:
            signal.signal(signal.SIGTERM, previous_sigterm)
        def code_for(report):
            progress(f"{args.command}: {report['result']}; restoration={report['restoration']}; evidence={directory}")
            return {"PASS": 0, "CAPTURED": 0, "FAIL": 1, "INCOMPLETE": 2}[report["result"]]
        from concurrent.futures import Future
        if isinstance(result, Future):
            outcome = Future()
            def publish(future):
                if future.cancelled():
                    outcome.cancel()
                    return
                if not outcome.set_running_or_notify_cancel():
                    return
                try:
                    outcome.set_result(code_for(future.result()))
                except BaseException as exc:
                    outcome.set_exception(exc)
            result.add_done_callback(publish)
            return outcome
        return code_for(result)


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (Incomplete, CaptureError, OSError, ValueError) as exc:
        progress("INCOMPLETE: " + str(exc))
        raise SystemExit(2)
