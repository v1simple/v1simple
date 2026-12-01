"""Bounded ADB control and fresh UI observations for an explicitly selected device.

The caller owns policy, evidence storage and restoration. Host request/completion
bounds and Android uptime are observations, not a synchronized rendering clock.
"""

from __future__ import annotations

import math
import base64
import binascii
import json
import hashlib
import os
import queue
import re
import subprocess
import time
import threading
import uuid
import xml.etree.ElementTree as ET
from dataclasses import dataclass, replace
from pathlib import Path
from types import MappingProxyType
from typing import Callable, Mapping

OBSERVER_PACKAGE = "org.v1simple.observer"
OBSERVER_VERSION = "1.4"
OBSERVER_VERSION_CODE = "5"
OBSERVER_COMPONENT = OBSERVER_PACKAGE + "/.Observer"
CONTROL_COMPONENT = OBSERVER_PACKAGE + "/.Control"
STREAM_COMPONENT = OBSERVER_PACKAGE + "/.Stream"


class AndroidError(RuntimeError):
    """ADB admission, observation or semantic selection failed."""


class AndroidControlError(AndroidError):
    """A single controller invocation failed; it must never be redispatched."""

    def __init__(self, code: str, receipt: Mapping | None = None, *,
                 host_start_ns: int | None = None, host_end_ns: int | None = None,
                 snapshot: UiSnapshot | None = None, node: UiNode | None = None,
                 raw_control_response: str | None = None):
        self.code = code
        self.control_receipt = MappingProxyType(dict(receipt or {}))
        self.host_start_ns = host_start_ns
        self.host_end_ns = host_end_ns
        self.snapshot = snapshot
        self.node = node
        self.raw_control_response = raw_control_response
        super().__init__("Android semantic control failed: " + code)


class AndroidObservationDeadline(AndroidError):
    """A fresh read could not start within its remaining observation budget."""

    def __init__(self, code: str):
        if code not in {"expired_first_read", "insufficient_observer_budget"}:
            raise ValueError("unsupported Android observation deadline code")
        self.code = code
        self.observation_retries: tuple[dict[str, int | str], ...] = ()
        super().__init__("Android observation budget exhausted: " + code)


class AndroidObservationTransient(AndroidError):
    """A validated read missed a changing window; it contains no UI result."""

    def __init__(self, code: str, *, observer_apk_sha256: str | None = None):
        if code not in {"hierarchy_changed", "root_unavailable", "foreground_changed"}:
            raise ValueError("unsupported transient Android observation code")
        self.code = code
        self.boot_id: str | None = None
        self.observer_apk_sha256 = observer_apk_sha256
        super().__init__("Android UI observation temporarily unavailable: " + code)


@dataclass(frozen=True)
class UiNode:
    attributes: Mapping[str, str]
    bounds: tuple[int, int, int, int]
    parent_index: int | None = None

    @property
    def text(self) -> str:
        return self.attributes.get("text", "")

    @property
    def resource_id(self) -> str:
        return self.attributes.get("resource-id", "")

    @property
    def content_desc(self) -> str:
        return self.attributes.get("content-desc", "")

    @property
    def package(self) -> str:
        return self.attributes.get("package", "")

    @property
    def class_name(self) -> str:
        return self.attributes.get("class", "")

    @property
    def enabled(self) -> bool:
        return self.attributes.get("enabled") == "true"

    @property
    def clickable(self) -> bool:
        return self.attributes.get("clickable") == "true"

    @property
    def long_clickable(self) -> bool:
        return self.attributes.get("long-clickable") == "true"

    @property
    def checked(self) -> bool:
        return self.attributes.get("checked") == "true"

    @property
    def selected(self) -> bool:
        return self.attributes.get("selected") == "true"

    @property
    def visible(self) -> bool:
        return self.attributes.get("visible-to-user", "true") == "true"

    @property
    def center(self) -> tuple[int, int]:
        left, top, right, bottom = self.bounds
        return ((left + right) // 2, (top + bottom) // 2)


@dataclass(frozen=True)
class Selector:
    text: str | None = None
    resource_id: str | None = None
    content_desc: str | None = None
    package: str | None = None
    class_name: str | None = None
    enabled: bool | None = None
    clickable: bool | None = None
    checked: bool | None = None
    selected: bool | None = None
    visible: bool | None = None

    def matches(self, node: UiNode) -> bool:
        return all(value is None or getattr(node, key) == value
                   for key, value in vars(self).items())


@dataclass(frozen=True)
class UiSnapshot:
    nodes: tuple[UiNode, ...]
    raw_xml: str
    host_start_ns: int
    host_end_ns: int
    device_uptime_before_s: float
    device_uptime_after_s: float
    foreground_activity: str
    boot_id: str
    device_observation_start_ns: int | None = None
    device_observation_end_ns: int | None = None
    observation_backend: str = "uiautomator"
    observer_apk_sha256: str | None = None
    observer_protocol: str | None = None
    observer_version: str | None = None
    observation_retries: tuple[dict[str, int | str], ...] = ()

    def select_unique(self, selector: Selector) -> UiNode:
        if all(value is None for value in vars(selector).values()):
            raise AndroidError("a UI selector must name an attribute")
        matches = [node for node in self.nodes if selector.matches(node)]
        if len(matches) != 1:
            raise AndroidError(f"UI selector matched {len(matches)} nodes; expected exactly one")
        return matches[0]


@dataclass(frozen=True)
class ActionResult:
    host_start_ns: int
    host_end_ns: int
    snapshot: UiSnapshot
    node: UiNode
    matched_node: UiNode | None = None
    observation_retries: tuple[dict[str, int | str], ...] = ()
    input_method: str = "adb_gesture"
    control_receipt: Mapping | None = None


@dataclass(frozen=True)
class AndroidInfo:
    serial: str
    model: str
    android_release: str
    sdk: int
    boot_id: str


@dataclass(frozen=True)
class PackageInfo:
    package: str
    version_name: str
    version_code: str


@dataclass(frozen=True)
class ClockProbe:
    boot_id: str
    host_start_ns: int
    host_end_ns: int
    device_lower_ns: int
    device_upper_ns: int
    raw_uptime: str

    def __post_init__(self):
        values = (self.host_start_ns, self.host_end_ns, self.device_lower_ns, self.device_upper_ns)
        if (not isinstance(self.boot_id, str) or not self.boot_id or any(type(v) is not int for v in values)
                or self.host_start_ns <= 0 or self.host_end_ns < self.host_start_ns
                or self.device_lower_ns < 0 or self.device_upper_ns-self.device_lower_ns != 10_000_000
                or not isinstance(self.raw_uptime, str)):
            raise AndroidError("clock probe has invalid identity or bounds")
        match = re.fullmatch(r"(0|[1-9][0-9]*)\.([0-9]{2})\s+[0-9]+\.[0-9]{2}", self.raw_uptime)
        if (match is None or int(match[1])*1_000_000_000+int(match[2])*10_000_000 != self.device_lower_ns):
            raise AndroidError("clock probe bounds do not match its original proc value")

    def to_dict(self):
        return dict(vars(self), quantization_ns=10_000_000, device_clock="CLOCK_BOOTTIME")

    @classmethod
    def from_dict(cls, value):
        try:
            if not isinstance(value, Mapping):
                raise AndroidError("clock probe evidence is not an object")
            if (value.get("quantization_ns", 10_000_000) != 10_000_000
                    or value.get("device_clock", "CLOCK_BOOTTIME") != "CLOCK_BOOTTIME"):
                raise AndroidError("clock probe uses an unsupported clock or quantization")
            return cls(**{name: value[name] for name in
                          ("boot_id", "host_start_ns", "host_end_ns", "device_lower_ns", "device_upper_ns", "raw_uptime")})
        except (KeyError, TypeError) as exc:
            raise AndroidError("clock probe evidence is incomplete") from exc


@dataclass(frozen=True)
class ClockBridge:
    """Equal-rate boottime bridge admitted only by consistent bracketing probes.

    Every offset bound includes the full host request/return interval and the
    proc file's 10 ms truncation. No symmetric ADB delay is assumed. Mapping
    outside the pre/post calibration span or inconsistent offsets is refused.
    """
    before: tuple[ClockProbe, ...]
    after: tuple[ClockProbe, ...]
    boot_id: str
    offset_lower_ns: int
    offset_upper_ns: int
    device_lower_ns: int
    device_upper_ns: int

    @classmethod
    def from_probes(cls, before, after):
        try:
            before, after = tuple(before), tuple(after)
        except TypeError as exc:
            raise AndroidError("clock bridge requires pre/post probe collections") from exc
        probes = before + after
        if not before or not after or any(not isinstance(p, ClockProbe) for p in probes):
            raise AndroidError("clock bridge requires pre- and post-capture boottime probes")
        boots = {p.boot_id for p in probes}
        if (len(boots) != 1 or not next(iter(boots))
                or any(p.host_start_ns <= 0 or p.host_end_ns < p.host_start_ns
                       or p.device_lower_ns < 0 or p.device_upper_ns-p.device_lower_ns != 10_000_000 for p in probes)
                or any(b.host_start_ns < a.host_end_ns or b.device_lower_ns < a.device_lower_ns
                       for a, b in zip(probes, probes[1:]))):
            raise AndroidError("clock bridge probes changed boot, regressed or have invalid bounds")
        low = max(p.host_start_ns-p.device_upper_ns for p in probes)
        high = min(p.host_end_ns-p.device_lower_ns for p in probes)
        first, last = max(p.device_upper_ns for p in before), min(p.device_lower_ns for p in after)
        if low > high or first >= last:
            raise AndroidError("clock bridge has inconsistent offsets or no bracketed capture span")
        return cls(before, after, next(iter(boots)), low, high, first, last)

    def map_interval(self, start_ns: int, end_ns: int) -> tuple[int, int]:
        if (type(start_ns) is not int or type(end_ns) is not int
                or not self.device_lower_ns <= start_ns <= end_ns <= self.device_upper_ns):
            raise AndroidError("Android observation is outside its admitted clock bridge")
        return start_ns+self.offset_lower_ns, end_ns+self.offset_upper_ns

    def to_dict(self):
        return {"schema": 1, "boot_id": self.boot_id, "device_clock": "CLOCK_BOOTTIME",
                "mapping": "equal-rate offset bounded by consistent pre/post probes; no extrapolation",
                "offset_bounds_ns": [self.offset_lower_ns, self.offset_upper_ns],
                "device_bounds_ns": [self.device_lower_ns, self.device_upper_ns],
                "offset_uncertainty_ns": self.offset_upper_ns-self.offset_lower_ns,
                "before": [p.to_dict() for p in self.before], "after": [p.to_dict() for p in self.after]}


@dataclass(frozen=True)
class StreamSample:
    seq: int
    state: str
    device_start_ns: int
    device_end_ns: int
    root_package: str | None
    window_id: int | None
    nodes: tuple[UiNode, ...]
    raw_xml: str | None
    host_received_ns: int
    host_receipt_bounds_ns: tuple[int, int]
    boot_id: str
    observer_apk_sha256: str
    request: str
    error: str | None
    xml_path: str | None
    xml_sha256: str | None
    root_observed_ns: int | None = None
    nodes_visited: int | None = None
    observation_scope: str = "full_hierarchy"
    resource_queries: tuple[dict, ...] = ()


def parse_ui(xml: str) -> tuple[UiNode, ...]:
    try:
        root = ET.fromstring(xml)
    except ET.ParseError as exc:
        raise AndroidError("UI dump is not valid XML") from exc
    if root.tag != "hierarchy":
        raise AndroidError("UI dump has no hierarchy root")
    nodes = []
    def append_node(element: ET.Element, parent_index: int | None) -> None:
        match = re.fullmatch(r"\[(-?\d+),(-?\d+)\]\[(-?\d+),(-?\d+)\]", element.get("bounds", ""))
        if match is None:
            raise AndroidError("UI node has invalid bounds")
        bounds = tuple(int(value) for value in match.groups())
        if bounds[2] < bounds[0] or bounds[3] < bounds[1]:
            raise AndroidError("UI node has reversed bounds")
        own_index = len(nodes)
        nodes.append(UiNode(MappingProxyType(dict(element.attrib)), bounds, parent_index))
        for child in element:
            if child.tag == "node":
                append_node(child, own_index)

    for element in root:
        if element.tag == "node":
            append_node(element, None)
    if not nodes:
        raise AndroidError("UI hierarchy contains no nodes")
    return tuple(nodes)


def _package(package: str) -> str:
    if re.fullmatch(r"[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+", package) is None:
        raise ValueError("invalid Android package name")
    return package


def _resource_ids(values):
    if values is None:
        return ()
    if not isinstance(values, (tuple, list)) or not 1 <= len(values) <= 20:
        raise ValueError("resource queries require one to twenty explicit resource IDs")
    if (any(not isinstance(value, str) or re.fullmatch(
            r"[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)*:id/[A-Za-z_][A-Za-z0-9_]*",value) is None
            or len(value) > 256 for value in values) or len(set(values)) != len(values)):
        raise ValueError("resource IDs must be distinct canonical package:id/name strings")
    return tuple(values)


class AndroidDevice:
    def __init__(self, serial: str, *, adb: str = "adb", timeout_s: float = 15,
                 runner: Callable = subprocess.run, clock_ns: Callable = time.monotonic_ns,
                 observation_backend: str = "uiautomator", observer_apk_sha256: str | None = None,
                 popen_factory: Callable = subprocess.Popen):
        if not serial or serial.startswith("-") or any(char.isspace() for char in serial):
            raise ValueError("an explicit Android serial is required")
        if not math.isfinite(timeout_s) or timeout_s <= 0:
            raise ValueError("ADB timeout must be finite and positive")
        if observation_backend not in {"uiautomator", "observer"}:
            raise ValueError("Android observation backend must be uiautomator or observer")
        if observer_apk_sha256 is not None and not re.fullmatch(r"[a-f0-9]{64}", observer_apk_sha256):
            raise ValueError("expected observer APK SHA256 must be 64 lowercase hexadecimal characters")
        self.serial = serial
        self.adb = adb
        self.timeout_s = timeout_s
        self.observation_backend = observation_backend
        self.observer_apk_sha256 = observer_apk_sha256
        self._runner = runner
        self._clock_ns = clock_ns
        self._popen_factory = popen_factory
        self._active_stream = None

    def _no_stream(self):
        if self._active_stream is not None:
            raise AndroidError("Android input and one-shot observation are unavailable during the owned read-only stream")

    @classmethod
    def select(cls, serial: str, **kwargs) -> AndroidDevice:
        device = cls(serial, **kwargs)
        output = device._run(["devices", "-l"], selected=False).decode("utf-8", errors="strict")
        entries = [line.split() for line in output.splitlines()
                   if line.strip() and not line.startswith("List of devices attached")]
        matches = [entry for entry in entries if entry[0] == serial]
        if len(matches) != 1:
            raise AndroidError("selected Android serial is missing or ambiguous")
        if len(matches[0]) < 2 or matches[0][1] != "device":
            raise AndroidError("selected Android device is offline, unauthorized or unavailable")
        return device

    def _run(self, args: list[str], *, selected: bool = True,
             deadline_ns: int | None = None) -> bytes:
        timeout = self.timeout_s
        if deadline_ns is not None:
            timeout = min(timeout, (deadline_ns - self._clock_ns()) / 1e9)
        if timeout <= 0:
            raise AndroidError("Android operation exceeded its deadline")
        command = [self.adb, *(["-s", self.serial] if selected else []), *args]
        try:
            result = self._runner(command, capture_output=True, check=False, timeout=timeout)
        except (OSError, subprocess.TimeoutExpired) as exc:
            raise AndroidError("ADB command failed to start or exceeded its deadline") from exc
        if result.returncode != 0:
            # Device output can contain private UI or identifiers; caller owns raw evidence.
            raise AndroidError(f"ADB command failed with exit status {result.returncode}")
        return result.stdout

    def _text(self, args: list[str], deadline_ns: int | None = None) -> str:
        try:
            return self._run(args, deadline_ns=deadline_ns).decode("utf-8", errors="strict").strip()
        except UnicodeDecodeError as exc:
            raise AndroidError("ADB returned invalid UTF-8") from exc

    def _boot_id(self, deadline_ns: int | None = None) -> str:
        value = self._text(["shell", "cat", "/proc/sys/kernel/random/boot_id"], deadline_ns)
        try:
            return str(uuid.UUID(value))
        except ValueError as exc:
            raise AndroidError("Android boot identity is unavailable") from exc

    def _uptime(self, deadline_ns: int) -> float:
        try:
            value = float(self._text(["shell", "cat", "/proc/uptime"], deadline_ns).split()[0])
        except (ValueError, IndexError) as exc:
            raise AndroidError("Android uptime is unavailable") from exc
        if not math.isfinite(value) or value < 0:
            raise AndroidError("Android uptime is invalid")
        return value

    def _foreground(self, deadline_ns: int) -> str:
        output = self._text(["shell", "dumpsys", "activity", "activities"], deadline_ns)
        matches = re.findall(r"(?:mResumedActivity|topResumedActivity)\s*[:=]\s*ActivityRecord\{[^\n]*?\su\d+\s+([A-Za-z0-9_.$]+/[A-Za-z0-9_.$]+)", output)
        if len(set(matches)) != 1:
            raise AndroidError("Android foreground activity is unavailable or ambiguous")
        return matches[0]

    def info(self) -> AndroidInfo:
        deadline = self._clock_ns() + int(self.timeout_s * 1e9)
        model = self._text(["shell", "getprop", "ro.product.model"], deadline)
        release = self._text(["shell", "getprop", "ro.build.version.release"], deadline)
        try:
            sdk = int(self._text(["shell", "getprop", "ro.build.version.sdk"], deadline))
        except ValueError as exc:
            raise AndroidError("Android SDK version is unavailable") from exc
        if not model or not release or sdk <= 0:
            raise AndroidError("Android version information is incomplete")
        return AndroidInfo(self.serial, model, release, sdk, self._boot_id(deadline))

    def package_info(self, package: str, *, deadline_ns: int | None = None) -> PackageInfo:
        output = self._text(["shell", "dumpsys", "package", _package(package)], deadline_ns)
        names = set(re.findall(r"^\s*versionName=(\S+)\s*$", output, re.MULTILINE))
        codes = set(re.findall(r"^\s*versionCode=(\d+)\b", output, re.MULTILINE))
        if len(names) != 1 or len(codes) != 1:
            raise AndroidError("Android package version is missing or ambiguous")
        return PackageInfo(package, names.pop(), codes.pop())

    def launch(self, package: str) -> None:
        self._no_stream()
        package = _package(package)
        deadline = self._clock_ns() + int(self.timeout_s * 1e9)
        output = self._text(["shell", "cmd", "package", "resolve-activity", "--brief", "-a",
                             "android.intent.action.MAIN", "-c", "android.intent.category.LAUNCHER",
                             package], deadline)
        component = output.splitlines()[-1] if output else ""
        if re.fullmatch(re.escape(package) + r"/[A-Za-z0-9_.$]+", component) is None:
            raise AndroidError("Android package has no unique launcher activity")
        output = self._text(["shell", "am", "start", "-W", "-n", component], deadline)
        if re.search(r"^Status:\s*ok\s*$", output, re.MULTILINE) is None:
            raise AndroidError("Android activity launch did not report success")

    def force_stop(self, package: str) -> None:
        if package != OBSERVER_PACKAGE:
            self._no_stream()
        self._run(["shell", "am", "force-stop", _package(package)])

    def screen_timeout_ms(self, *, deadline_ns: int | None = None) -> int:
        """Read only the system screen-off timeout; preserve 'never' values."""
        value = self._text(["shell", "settings", "get", "system", "screen_off_timeout"], deadline_ns)
        if not re.fullmatch(r"0|[1-9][0-9]*", value) or len(value) > 10 or int(value) > 2147483647:
            raise AndroidError("Android screen timeout is not a canonical supported integer")
        return int(value)

    def set_screen_timeout_ms(self, value: int) -> int:
        """Write one known setting once, then independently verify its readback.

        The caller must durably journal the original value before this method.
        An uncertain write or failed readback is never retried here.
        """
        self._no_stream()
        if type(value) is not int or not 0 <= value <= 2147483647:
            raise ValueError("Android screen timeout must be an integer from 0 to 2147483647")
        deadline = self._clock_ns() + int(self.timeout_s * 1e9)
        self._run(["shell", "settings", "put", "system", "screen_off_timeout", str(value)],
                  deadline_ns=deadline)
        observed = self.screen_timeout_ms(deadline_ns=deadline)
        if observed != value:
            raise AndroidError("Android screen timeout write did not match independent readback")
        return observed

    def wake(self) -> None:
        """Request wake-up without a power toggle, unlocking or settings changes."""
        self._no_stream()
        self._run(["shell", "input", "keyevent", "224"])

    def clock_probes(self, *, count: int = 5) -> tuple[ClockProbe, ...]:
        """Fast read-only proc boottime probes, pinned to one Android boot."""
        if type(count) is not int or not 1 <= count <= 20:
            raise ValueError("clock probe count must be an integer from 1 to 20")
        deadline = self._clock_ns()+int(self.timeout_s*1e9)
        boot = self._boot_id(deadline)
        probes = []
        for _ in range(count):
            start = self._clock_ns()
            raw = self._text(["shell", "cat", "/proc/uptime"], deadline)
            end = self._clock_ns()
            match = re.fullmatch(r"(0|[1-9][0-9]*)\.([0-9]{2})\s+[0-9]+\.[0-9]{2}", raw)
            if match is None:
                raise AndroidError("proc boottime probe does not have its supported 10 ms format")
            low = int(match[1])*1_000_000_000+int(match[2])*10_000_000
            probes.append(ClockProbe(boot, start, end, low, low+10_000_000, raw))
        if self._boot_id(deadline) != boot:
            raise AndroidError("Android boot changed during clock probes")
        return tuple(probes)

    def start_observations(self, *, duration_ms: int, interval_ms: int = 50,
                           output_directory: str | Path, resource_ids=None) -> AndroidObservationStream:
        """Start one bounded passive session; actions remain disabled until finish."""
        self._no_stream()
        resource_ids = _resource_ids(resource_ids)
        if self.observation_backend != "observer":
            raise AndroidError("continuous observation requires the explicit observer backend")
        if type(duration_ms) is not int or not 100 <= duration_ms <= 60000:
            raise ValueError("observation duration must be 100..60000 integer milliseconds")
        if type(interval_ms) is not int or not 20 <= interval_ms <= 1000:
            raise ValueError("observation interval must be 20..1000 integer milliseconds")
        deadline = self._clock_ns()+int(self.timeout_s*1e9)
        try:
            sdk = int(self._text(["shell", "getprop", "ro.build.version.sdk"], deadline))
        except ValueError as exc:
            raise AndroidError("Android stream SDK version is unavailable") from exc
        if sdk < 34:
            raise AndroidError("fresh continuous observations require Android API 34 cache control")
        boot, digest = self._boot_id(deadline), self._observer_identity(deadline)
        stream = AndroidObservationStream(self, output_directory, duration_ms, interval_ms, boot, digest, resource_ids)
        self._active_stream = stream
        return stream

    def _observer_identity(self, deadline_ns: int) -> str:
        package = self.package_info(OBSERVER_PACKAGE, deadline_ns=deadline_ns)
        if (package.version_name, package.version_code) != (OBSERVER_VERSION, OBSERVER_VERSION_CODE):
            raise AndroidError("Android observer version does not match the selected protocol")
        installed_path = self._text(["shell", "pm", "path", OBSERVER_PACKAGE], deadline_ns)
        match = re.fullmatch(r"package:(/data/app/[A-Za-z0-9_~./+=-]+/base\.apk)", installed_path)
        if match is None or "/" + OBSERVER_PACKAGE + "-" not in match[1] or ".." in match[1].split("/"):
            raise AndroidError("Android observer does not have one validated owned APK path")
        digest = self._text(["shell", "sha256sum", match[1]], deadline_ns).split()
        if len(digest) != 2 or not re.fullmatch(r"[a-f0-9]{64}", digest[0]) or digest[1] != match[1]:
            raise AndroidError("Android observer APK identity is unavailable")
        apk_sha256 = digest[0]
        if self.observer_apk_sha256 is not None and self.observer_apk_sha256 != apk_sha256:
            raise AndroidError("installed Android observer APK does not match the selected build")
        return apk_sha256

    def _observer_xml(self, deadline_ns: int) -> tuple[str, int, int, str]:
        apk_sha256 = self._observer_identity(deadline_ns)
        request = uuid.uuid4().hex
        remaining_ms = (deadline_ns - self._clock_ns()) // 1_000_000
        if remaining_ms < 1100:
            raise AndroidObservationDeadline("insufficient_observer_budget")
        try:
            output = self._text(["shell", "am", "instrument", "-w", "-r", "-e", "request", request,
                                 "-e", "timeout_ms", str(min(5000, remaining_ms - 1000)),
                                 OBSERVER_COMPONENT], deadline_ns)
        except AndroidError:
            self.force_stop(OBSERVER_PACKAGE)
            raise
        fields = {}
        for line in output.splitlines():
            if line.startswith("INSTRUMENTATION_RESULT: ") and "=" in line:
                key, value = line[len("INSTRUMENTATION_RESULT: "):].split("=", 1)
                if key in fields:
                    raise AndroidError("Android observer returned duplicate result fields")
                fields[key] = value
        if (fields.get("request") != request or fields.get("observer_protocol") != "1"
                or fields.get("observer_version") != OBSERVER_VERSION):
            raise AndroidError("Android observer result is stale or has an unsupported protocol")
        if fields.get("observer_error"):
            if not re.search(r"^INSTRUMENTATION_CODE:\s*0\s*$", output, re.MULTILINE):
                raise AndroidError("Android observer error result is incomplete")
            known_errors = {"invalid_arguments", "deadline_exceeded", "automation_unavailable",
                            "root_unavailable", "hierarchy_too_large", "hierarchy_limit_exceeded",
                            "hierarchy_text_limit_exceeded", "hierarchy_changed", "observation_failed"}
            reason = fields["observer_error"] if fields["observer_error"] in known_errors else "unknown_error"
            if reason in {"hierarchy_changed", "root_unavailable"}:
                raise AndroidObservationTransient(reason, observer_apk_sha256=apk_sha256)
            raise AndroidError(f"Android observer could not complete a fresh hierarchy: {reason}")
        if not re.search(r"^INSTRUMENTATION_CODE:\s*-1\s*$", output, re.MULTILINE):
            raise AndroidError("Android observer did not complete successfully")
        try:
            data = base64.b64decode(fields.get("xml_base64", ""), validate=True)
            if not data or len(data) > 196608:
                raise ValueError()
            xml = data.decode("utf-8", errors="strict")
            start_ns = int(fields["device_start_ns"])
            end_ns = int(fields["device_end_ns"])
            count = int(fields["node_count"])
            if start_ns <= 0 or end_ns < start_ns or not 1 <= count <= 5000:
                raise ValueError()
            if len(parse_ui(xml)) != count:
                raise ValueError()
        except (ValueError, KeyError, binascii.Error) as exc:
            raise AndroidError("Android observer returned incomplete or invalid hierarchy data") from exc
        return xml, start_ns, end_ns, apk_sha256

    def snapshot(self, *, deadline_ns: int | None = None) -> UiSnapshot:
        """Return one complete fresh read, retaining bounded transient attempts."""
        self._no_stream()
        start = self._clock_ns()
        deadline = start + int(self.timeout_s * 1e9)
        if deadline_ns is not None:
            if type(deadline_ns) is not int:
                raise ValueError("Android observation deadline must be integer monotonic nanoseconds")
            deadline = min(deadline, deadline_ns)
        if deadline <= start:
            raise AndroidObservationDeadline("expired_first_read")
        retries = []
        admitted_identity = None
        while True:
            read_start = self._clock_ns()
            try:
                snapshot = self._snapshot_once(deadline_ns=deadline)
            except AndroidObservationTransient as exc:
                identity = (exc.boot_id, exc.observer_apk_sha256)
                if admitted_identity is not None and identity != admitted_identity:
                    raise AndroidError("Android observation identity changed during fresh reads") from exc
                admitted_identity = identity
                read_end = self._clock_ns()
                retries.append({"code": exc.code, "host_start_ns": read_start, "host_end_ns": read_end})
                remaining_s = (deadline - read_end) / 1e9
                if remaining_s <= 0:
                    exhausted = AndroidObservationDeadline("expired_first_read")
                    exhausted.observation_retries = tuple(retries)
                    raise exhausted from exc
                time.sleep(min(0.05, remaining_s))
                continue
            except AndroidObservationDeadline as exc:
                exc.observation_retries = tuple(retries)
                raise
            identity = (snapshot.boot_id, snapshot.observer_apk_sha256)
            if admitted_identity is not None and identity != admitted_identity:
                raise AndroidError("Android observation identity changed during fresh reads")
            return replace(snapshot, observation_retries=tuple(retries))

    def _snapshot_once(self, *, deadline_ns: int) -> UiSnapshot:
        start = self._clock_ns()
        deadline = deadline_ns
        if deadline <= start:
            raise AndroidObservationDeadline("expired_first_read")
        remote = f"/sdcard/v1simple-ui-{uuid.uuid4().hex}.xml"
        boot_id = self._boot_id(deadline)
        uptime_before = self._uptime(deadline)
        foreground = self._foreground(deadline)
        observation_start = observation_end = None
        observer_sha256 = None
        try:
            if self.observation_backend == "observer":
                xml, observation_start, observation_end, observer_sha256 = self._observer_xml(deadline)
            else:
                self._run(["shell", "rm", "-f", remote], deadline_ns=deadline)
                output = self._text(["shell", "uiautomator", "dump", remote], deadline)
                if "UI hierchary dumped to:" not in output and "UI hierarchy dumped to:" not in output:
                    raise AndroidError("UI dump did not report a fresh hierarchy")
                xml = self._text(["shell", "cat", remote], deadline)
            nodes = parse_ui(xml)
            uptime_after = self._uptime(deadline)
            if (observation_start is not None and observation_end is not None
                    and not uptime_before - 0.02 <= observation_start / 1e9 <= observation_end / 1e9 <= uptime_after + 0.02):
                raise AndroidError("Android observer clock bounds do not match this observation")
            if self._boot_id(deadline) != boot_id or uptime_after < uptime_before:
                raise AndroidError("Android restarted during UI observation")
            if self._foreground(deadline) != foreground:
                raise AndroidObservationTransient("foreground_changed", observer_apk_sha256=observer_sha256)
        except AndroidObservationTransient as exc:
            # A temporary missing root must not hide a reboot or authorize an
            # action on another Android session during a read retry.
            if self._boot_id(deadline) != boot_id:
                raise AndroidError("Android restarted during UI observation") from exc
            exc.boot_id = boot_id
            raise
        finally:
            # Cleanup has its own bounded allowance, even when observation timed out.
            if self.observation_backend == "uiautomator":
                self._run(["shell", "rm", "-f", remote])
        return UiSnapshot(nodes, xml, start, self._clock_ns(), uptime_before, uptime_after,
                          foreground, boot_id, observation_start, observation_end, self.observation_backend,
                          observer_sha256, "1" if observer_sha256 else None,
                          OBSERVER_VERSION if observer_sha256 else None)

    def tap(self, selector: Selector, *, clickable_ancestor: bool = False,
            hold_ms: int = 0) -> ActionResult:
        if type(hold_ms) is not int or not 0 <= hold_ms <= 5000:
            raise ValueError("UI hold duration must be an integer from 0 to 5000 milliseconds")
        deadline = self._clock_ns() + int(self.timeout_s * 1e9)
        snapshot = self.snapshot(deadline_ns=deadline)
        node = snapshot.select_unique(selector)
        matched_node = node
        if not node.enabled or not node.visible:
            raise AndroidError("selected UI node is disabled or not visible")
        while clickable_ancestor and not node.clickable and node.parent_index is not None:
            node = snapshot.nodes[node.parent_index]
            if not node.enabled or not node.visible:
                raise AndroidError("selected UI node has a disabled or hidden ancestor")
        left, top, right, bottom = node.bounds
        if not node.enabled or not node.clickable or left < 0 or top < 0 or right <= left or bottom <= top:
            raise AndroidError("selected UI node is not an enabled clickable area")
        start = self._clock_ns()
        if deadline - start <= hold_ms * 1_000_000:
            raise AndroidError("Android input deadline expired before dispatch")
        coordinates = [str(value) for value in node.center]
        if hold_ms:
            self._run(["shell", "input", "swipe", *coordinates, *coordinates, str(hold_ms)],
                      deadline_ns=deadline)
        else:
            self._run(["shell", "input", "tap", *coordinates], deadline_ns=deadline)
        return ActionResult(start, self._clock_ns(), snapshot, node, matched_node, snapshot.observation_retries)

    def long_press(self, selector: Selector, *, duration_ms: int = 900,
                   clickable_ancestor: bool = False) -> ActionResult:
        if type(duration_ms) is not int or not 1 <= duration_ms <= 5000:
            raise ValueError("UI long press must last from 1 to 5000 integer milliseconds")
        return self.tap(selector, clickable_ancestor=clickable_ancestor, hold_ms=duration_ms)

    def semantic_long_click(self, selector: Selector) -> ActionResult:
        """Revalidate a semantic target and invoke ACTION_LONG_CLICK once."""
        return self._semantic_action(selector, "long_click")

    def semantic_click(self, selector: Selector) -> ActionResult:
        """Revalidate a semantic target and invoke ACTION_CLICK once."""
        return self._semantic_action(selector, "click")

    def _semantic_action(self, selector: Selector, action: str) -> ActionResult:
        """One explicitly selected semantic action, without input retries.

        The controller's acceptance is an input receipt, not an application or
        detector verdict. No controller failure or uncertain input is retried.
        """
        if action not in {"click", "long_click"}:
            raise ValueError("unsupported Android semantic action")
        input_method = "semantic_" + action
        required_flag = "clickable" if action == "click" else "long_clickable"
        if self.observation_backend != "observer":
            raise AndroidError("semantic control requires the explicit observer backend")
        deadline = self._clock_ns() + int(self.timeout_s * 1e9)
        snapshot = self.snapshot(deadline_ns=deadline)
        node = snapshot.select_unique(selector)
        target = {key: node.attributes.get(key, "") for key in
                  ("package", "resource-id", "text", "content-desc", "class", "bounds")}
        if (not node.enabled or not node.visible or not getattr(node, required_flag)
                or not node.package or not node.resource_id.startswith(node.package + ":id/")
                or node.bounds[0] < 0 or node.bounds[1] < 0
                or node.bounds[2] <= node.bounds[0] or node.bounds[3] <= node.bounds[1]
                or node.attributes.get("password") == "true"):
            raise AndroidError("selected UI node is not a visible enabled semantic action target")
        if len([item for item in snapshot.nodes if item.package == node.package
                and item.resource_id == node.resource_id]) != 1:
            raise AndroidError("semantic control target package/id is ambiguous")
        if not snapshot.foreground_activity.startswith(node.package + "/"):
            raise AndroidError("semantic control target is outside the foreground package")
        if (self._boot_id(deadline) != snapshot.boot_id
                or self._foreground(deadline) != snapshot.foreground_activity):
            raise AndroidError("Android session changed before semantic control")
        digest = self._observer_identity(deadline)
        if digest != snapshot.observer_apk_sha256:
            raise AndroidError("Android helper identity changed before semantic control")
        uptime_before = self._uptime(deadline)
        request = uuid.uuid4().hex
        remaining_ms = (deadline - self._clock_ns()) // 1_000_000
        if remaining_ms < 1100:
            raise AndroidError("Android control deadline expired before dispatch")
        encoded = base64.b64encode(json.dumps(target, ensure_ascii=True).encode()).decode()
        if len(encoded) > 65536:
            raise AndroidError("Android semantic target exceeds the control argument limit")
        start = self._clock_ns()
        end = None
        output = None
        request_receipt = {"request": request, "input_method": input_method, "control_action": action,
                           "observer_apk_sha256": digest, "response_admitted": False}

        def failure(code: str, admitted: dict | None = None) -> AndroidControlError:
            receipt = request_receipt if admitted is None else dict(admitted, response_admitted=True)
            return AndroidControlError(code, receipt, host_start_ns=start,
                                       host_end_ns=end if end is not None else self._clock_ns(),
                                       snapshot=snapshot, node=node, raw_control_response=output)

        try:
            output = self._text(["shell", "am", "instrument", "-w", "-r", "-e", "request", request,
                                 "-e", "timeout_ms", str(min(5000, remaining_ms - 1000)),
                                 "-e", "action", action,
                                 "-e", "control_protocol", "2",
                                 "-e", "target_base64", encoded, CONTROL_COMPONENT], deadline)
        except AndroidError as exc:
            end = self._clock_ns()
            try:
                self.force_stop(OBSERVER_PACKAGE)
            except AndroidError:
                request_receipt["cleanup_failed"] = True
            raise failure("uncertain_dispatch") from exc
        end = self._clock_ns()
        fields = {}
        for line in output.splitlines():
            if line.startswith("INSTRUMENTATION_RESULT: ") and "=" in line:
                key, value = line[len("INSTRUMENTATION_RESULT: "):].split("=", 1)
                if key in fields:
                    raise failure("duplicate_result_fields")
                fields[key] = value
        receipt = dict(fields, input_method=input_method, observer_apk_sha256=digest)
        if (fields.get("request") != request or fields.get("control_protocol") != "2"
                or fields.get("control_version") != OBSERVER_VERSION
                or fields.get("control_action") != action):
            raise failure("stale_or_unsupported_result")
        if fields.get("control_error"):
            if not re.search(r"^INSTRUMENTATION_CODE:\s*0\s*$", output, re.MULTILINE):
                raise failure("incomplete_error_result")
            raise failure("controller_rejected_or_uncertain", receipt)
        try:
            if not re.search(r"^INSTRUMENTATION_CODE:\s*-1\s*$", output, re.MULTILINE):
                raise ValueError()
            times = {key: int(fields[key]) for key in
                     ("device_start_ns", "before_ns", "action_start_ns", "action_end_ns", "device_end_ns")}
            if not (0 < times["device_start_ns"] <= times["before_ns"] <= times["action_start_ns"]
                    <= times["action_end_ns"] <= times["device_end_ns"]):
                raise ValueError()
            data = base64.b64decode(fields["target_base64"], validate=True)
            if len(data) > 65536 or json.loads(data) != target:
                raise ValueError()
            if (fields.get("action_attempted") != "true" or fields.get("accepted") not in {"true", "false"}
                    or any(fields.get("target_" + key) != "true" for key in ("enabled", "visible", required_flag))
                    or any(fields.get("target_" + key) not in {"true", "false"}
                           for key in ("clickable", "long_clickable"))):
                raise ValueError()
        except (ValueError, KeyError, binascii.Error) as exc:
            raise failure("invalid_action_receipt") from exc
        try:
            uptime_after = self._uptime(deadline)
            if (self._boot_id(deadline) != snapshot.boot_id or uptime_after < uptime_before
                    or not uptime_before - 0.02 <= times["device_start_ns"] / 1e9
                    <= times["device_end_ns"] / 1e9 <= uptime_after + 0.02):
                raise AndroidError("action clock or boot changed")
            if self._observer_identity(deadline) != digest:
                raise AndroidError("helper identity changed after action")
        except AndroidError as exc:
            raise failure("post_action_identity_or_clock_check_failed", receipt) from exc
        receipt.update(times, accepted=fields["accepted"] == "true", action_attempted=True,
                       boot_id=snapshot.boot_id, response_admitted=True)
        receipt.update({"target_" + key.replace("-", "_"): value for key, value in target.items()})
        return ActionResult(start, end, snapshot, node, node, snapshot.observation_retries,
                            input_method, MappingProxyType(receipt))

    def screenshot(self, path: str | Path) -> dict[str, int | str]:
        start = self._clock_ns()
        data = self._run(["exec-out", "screencap", "-p"])
        if not data.startswith(b"\x89PNG\r\n\x1a\n") or not data.endswith(b"IEND\xaeB`\x82"):
            raise AndroidError("Android screenshot is not a complete PNG")
        destination = Path(path)
        temporary = destination.with_name(destination.name + f".{uuid.uuid4().hex}.tmp")
        try:
            with temporary.open("xb") as handle:
                handle.write(data)
            os.replace(temporary, destination)
        finally:
            temporary.unlink(missing_ok=True)
        return {"path": str(destination), "host_start_ns": start,
                "host_end_ns": self._clock_ns()}


class AndroidObservationStream:
    """Own one passive instrumentation process and bounded private evidence.

    Samples identify the native active-window root, never an inferred activity.
    A sample's host receipt time is not its Android observation timestamp.
    Always finish the stream before actions or one-shot instrumentation.
    """
    MAX_OUTPUT_BYTES = 32*1024*1024
    MAX_LINE_BYTES = 400000

    def __init__(self, device, directory, duration_ms, interval_ms, boot_id, digest, resource_ids=()):
        self.device, self.duration_ms, self.interval_ms = device, duration_ms, interval_ms
        self.boot_id, self.digest, self.request = boot_id, digest, uuid.uuid4().hex
        self.resource_ids = tuple(resource_ids)
        self.observation_scope = "resource_ids" if self.resource_ids else "full_hierarchy"
        self.directory = Path(directory).resolve()
        if any((p/".git").exists() for p in (self.directory, *self.directory.parents)):
            raise AndroidError("continuous UI evidence requires a private destination outside the repository")
        self.directory.mkdir(mode=0o700, parents=True, exist_ok=False)
        self.header = self.final = self.receipt = None
        self.samples, self.errors = [], []
        self._queue = queue.Queue(maxsize=2005)
        self._reader_done = threading.Event()
        self._reader_errors = []
        self._instrumentation_code = None
        self._total_xml_bytes = 0
        self._start_ns = device._clock_ns()
        self._deadline_ns = self._start_ns+(duration_ms+10000)*1_000_000
        self._raw_path, self._event_path = self.directory/"adb-output.txt", self.directory/"events.ndjson"
        raw = self._raw_path.open("xb")
        self._events = self._event_path.open("xb")
        self._raw_path.chmod(0o600)
        self._event_path.chmod(0o600)
        command = [device.adb, "-s", device.serial, "shell", "am", "instrument", "-w", "-r",
                   "-e", "request", self.request, "-e", "duration_ms", str(duration_ms),
                   "-e", "interval_ms", str(interval_ms), STREAM_COMPONENT]
        if self.resource_ids:
            encoded = base64.b64encode(json.dumps(self.resource_ids).encode()).decode()
            command[-1:-1] = ["-e", "resource_ids_base64", encoded]
        try:
            self._process = device._popen_factory(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        except (OSError, ValueError) as exc:
            raw.close()
            self._events.close()
            raise AndroidError("Android stream process could not start") from exc

        def read_output():
            total = 0
            try:
                while True:
                    start = device._clock_ns()
                    line = self._process.stdout.readline(self.MAX_LINE_BYTES+1)
                    end = device._clock_ns()
                    if not line:
                        break
                    total += len(line)
                    if len(line) > self.MAX_LINE_BYTES or total > self.MAX_OUTPUT_BYTES:
                        self._reader_errors.append("output_limit_exceeded")
                        self._process.terminate()
                        break
                    raw.write(line)
                    raw.flush()
                    if (line.startswith(b"INSTRUMENTATION_STATUS: stream_event=")
                            or line.startswith(b"INSTRUMENTATION_RESULT: stream_event=")
                            or line.startswith(b"INSTRUMENTATION_CODE:")):
                        self._queue.put_nowait((line, start, end))
            except (OSError, ValueError, queue.Full):
                self._reader_errors.append("output_read_failed")
            finally:
                raw.close()
                self._reader_done.set()

        self._reader = threading.Thread(target=read_output, name="android-observation-reader", daemon=True)
        try:
            self._reader.start()
        except BaseException as exc:
            # The caller has not received a stream handle yet. This constructor
            # must release its already spawned process and helper itself.
            cleanup = {"reader_started": False, "helper_force_stop": False,
                       "host_process_exited": False, "pipes_closed": False, "errors": []}
            try:
                try:
                    device.force_stop(OBSERVER_PACKAGE)
                    cleanup["helper_force_stop"] = True
                except AndroidError:
                    cleanup["errors"].append("helper_force_stop_failed")
                try:
                    if self._process.poll() is None:
                        self._process.terminate()
                    try:
                        self._process.wait(timeout=2)
                    except subprocess.TimeoutExpired:
                        self._process.kill()
                        self._process.wait(timeout=2)
                    cleanup["host_process_exited"] = True
                except (OSError, subprocess.TimeoutExpired):
                    cleanup["errors"].append("host_process_cleanup_failed")
            finally:
                close = getattr(self._process.stdout, "close", None)
                try:
                    if close is not None:
                        close()
                    cleanup["pipes_closed"] = True
                except OSError:
                    cleanup["errors"].append("host_pipe_close_failed")
                raw.close()
                self._events.close()
                self._reader_done.set()
            record = {"schema": 1, "request": self.request, "boot_id": boot_id,
                      "observer_apk_sha256": digest, "collection_complete": False,
                      "error": "output_reader_start_failed", "error_type": type(exc).__name__,
                      "host_bounds_ns": [self._start_ns, device._clock_ns()], "cleanup": cleanup}
            path = self.directory/"stream-start-error.json"
            with path.open("x") as handle:
                json.dump(record, handle, sort_keys=True, indent=2)
                handle.write("\n")
            path.chmod(0o600)
            if not isinstance(exc, Exception):
                raise
            error = AndroidError("Android stream reader could not start; owned cleanup receipt retained")
            error.stream_start_receipt = record
            raise error from exc

    @property
    def done(self):
        return self._reader_done.is_set() and self._process.poll() is not None

    @staticmethod
    def _json_pairs(pairs):
        result = {}
        for key, value in pairs:
            if key in result:
                raise ValueError("duplicate JSON field")
            result[key] = value
        return result

    def _consume(self, line, host_start, host_end):
        if type(host_start) is not int or type(host_end) is not int or not 0 < host_start <= host_end:
            raise AndroidError("Android stream host receipt clock regressed")
        if line.startswith(b"INSTRUMENTATION_CODE:"):
            match = re.fullmatch(rb"INSTRUMENTATION_CODE:\s*(-?[0-9]+)\s*", line)
            if self._instrumentation_code is not None or match is None:
                raise AndroidError("Android stream has an invalid completion code")
            self._instrumentation_code = int(match[1])
            return None
        try:
            value = base64.b64decode(line.split(b"=", 1)[1].strip(), validate=True)
            if len(value) > 300000:
                raise ValueError()
            event = json.loads(value, object_pairs_hook=self._json_pairs)
            if (not isinstance(event, dict) or event.get("request") != self.request
                    or type(event.get("stream_protocol")) is not int or event["stream_protocol"] != 1
                    or event.get("helper_version") != OBSERVER_VERSION
                    or event.get("helper_apk_sha256") != self.digest):
                raise ValueError()
        except (ValueError, IndexError, binascii.Error, UnicodeDecodeError) as exc:
            raise AndroidError("Android stream event is stale, malformed or has the wrong helper identity") from exc
        kind = event.get("kind")
        if self.final is not None:
            raise AndroidError("Android stream emitted content after its final receipt")
        if kind == "header":
            if (not line.startswith(b"INSTRUMENTATION_STATUS:") or self.header is not None
                    or event.get("duration_ms") != self.duration_ms
                    or event.get("interval_ms") != self.interval_ms
                    or event.get("max_nodes") != 5000 or event.get("max_xml_bytes") != 196608
                    or event.get("max_samples") != 2000 or event.get("max_total_xml_bytes") != 16777216
                    or event.get("window_identity_source") != "UiAutomation.active_window_root"
                    or event.get("cache_mode") != "clearCache_before_each_attempt"
                    or event.get("clock") != "elapsedRealtimeNanos" or event.get("sample_timeout_ms") != 500
                    or event.get("child_prefetching_strategy") != ("not_applicable" if self.resource_ids else "hybrid")
                    or event.get("child_prefetching_flags") != (0 if self.resource_ids else 4)
                    or event.get("observation_scope") != self.observation_scope
                    or event.get("resource_ids") != list(self.resource_ids)
                    or event.get("query_completion_semantics") != ("public_api_returned_list" if self.resource_ids else "not_applicable")
                    or type(event.get("device_start_ns")) is not int or event["device_start_ns"] <= 0
                    or type(event.get("helper_pid")) is not int or event["helper_pid"] <= 0):
                raise AndroidError("Android stream header has unsupported limits or observation sources")
            self.header = event
        elif kind == "sample":
            if not line.startswith(b"INSTRUMENTATION_STATUS:") or self.header is None or len(self.samples) >= 2000:
                raise AndroidError("Android stream sample lacks admission or exceeds its count limit")
            seq, start, end = event.get("seq"), event.get("device_start_ns"), event.get("device_end_ns")
            if (type(seq) is not int or seq != len(self.samples)+1
                    or type(start) is not int or type(end) is not int or not 0 < start <= end
                    or start < self.header["device_start_ns"]
                    or self.samples and start < self.samples[-1].device_end_ns):
                raise AndroidError("Android stream samples are missing, reordered or have invalid clock bounds")
            state, error = event.get("state"), event.get("error")
            package, window_id = event.get("root_package"), event.get("window_id")
            root_time = event.get("root_observed_ns")
            visited = event.get("nodes_visited")
            if type(visited) is not int or not 0 <= visited <= 5001:
                raise AndroidError("Android stream sample has invalid traversal progress")
            queries = event.get("resource_queries")
            if (not isinstance(queries, list) or len(queries) > len(self.resource_ids)
                    or any(not isinstance(row,dict) or row.get("resource_id") != self.resource_ids[index]
                           or type(row.get("match_count")) is not int or not 0 <= row["match_count"] <= 5000
                           for index,row in enumerate(queries))):
                raise AndroidError("Android stream resource query returns are missing, duplicated or invalid")
            xml = xml_path = xml_sha = None
            nodes = ()
            if state == "complete":
                try:
                    data = base64.b64decode(event["xml_base64"], validate=True)
                    if not 0 < len(data) <= 196608:
                        raise ValueError()
                    xml = data.decode("utf-8")
                    nodes = parse_ui(xml)
                    if ET.fromstring(xml).get("scope") != self.observation_scope:
                        raise ValueError()
                    if (type(event.get("node_count")) is not int or len(nodes) != event["node_count"]
                            or len(nodes) > 5000
                            or type(window_id) is not int or window_id < 0
                            or not isinstance(package, str) or not package or nodes[0].package != package
                            or nodes[0].attributes.get("window-id") != str(window_id) or error is not None
                            or type(root_time) is not int or not start <= root_time <= end):
                        raise ValueError()
                    if visited != len(nodes):
                        raise ValueError()
                    if self.resource_ids:
                        if (len(queries) != len(self.resource_ids) or any(n.parent_index is not None for n in nodes)
                                or nodes[0].attributes.get("observation-role") != "active_root"
                                or any(n.attributes.get("observation-role") != "resource_match"
                                       or n.attributes.get("query-resource-id") != n.resource_id
                                       or n.resource_id not in self.resource_ids
                                       or n.package != package
                                       or n.attributes.get("window-id") != str(window_id) for n in nodes[1:])
                                or any(sum(n.resource_id == row["resource_id"] for n in nodes[1:]) != row["match_count"]
                                       for row in queries)):
                            raise ValueError()
                    elif sum(n.parent_index is None for n in nodes) != 1 or queries:
                        raise ValueError()
                except (ValueError, TypeError, KeyError, binascii.Error, RecursionError) as exc:
                    raise AndroidError("Android stream complete hierarchy is invalid or lacks its native root identity") from exc
                path = self.directory/f"sample-{seq:05d}.xml"
                with path.open("xb") as stream:
                    stream.write(data)
                path.chmod(0o600)
                xml_path, xml_sha = str(path), hashlib.sha256(data).hexdigest()
                self._total_xml_bytes += len(data)
            elif state == "error":
                if (error not in {"root_unavailable", "cache_clear_failed", "hierarchy_changed", "hierarchy_limit_exceeded",
                                  "hierarchy_too_large", "hierarchy_text_limit_exceeded", "sample_deadline",
                                  "window_changed", "observation_failed", "resource_query_failed"} or "xml_base64" in event):
                    raise AndroidError("Android stream error sample is unsupported or contains a partial hierarchy")
                package = package if isinstance(package, str) and package else None
                window_id = window_id if type(window_id) is int and window_id >= 0 else None
            else:
                raise AndroidError("Android stream sample has no complete/error state")
            sample = StreamSample(seq, state, start, end, package, window_id, nodes, xml, host_end,
                                  (host_start, host_end), self.boot_id, self.digest, self.request, error, xml_path, xml_sha,
                                  root_time if type(root_time) is int else None, visited,
                                  self.observation_scope, tuple(dict(row) for row in queries))
            self.samples.append(sample)
        elif kind == "final":
            if self.header is None or not line.startswith(b"INSTRUMENTATION_RESULT:"):
                raise AndroidError("Android stream final result has no admitted session")
            gaps = [b.device_start_ns-a.device_end_ns for a, b in zip(self.samples, self.samples[1:])]
            end = event.get("device_end_ns")
            if (any(type(event.get(key)) is not int for key in
                    ("sample_count", "complete_count", "error_count", "total_xml_bytes", "max_device_gap_ns"))
                    or event.get("sample_count") != len(self.samples)
                    or event.get("complete_count") != sum(s.state == "complete" for s in self.samples)
                    or event.get("error_count") != sum(s.state == "error" for s in self.samples)
                    or event.get("cleanup") != "Instrumentation.finish"
                    or event.get("total_xml_bytes") != self._total_xml_bytes
                    or event.get("max_device_gap_ns") != max(gaps, default=0)
                    or event.get("device_start_ns") != self.header["device_start_ns"]
                    or type(end) is not int or end < self.header["device_start_ns"]
                    or self.samples and end < self.samples[-1].device_end_ns
                    or type(event.get("completed")) is not bool
                    or event.get("completed") is True and end < self.header["device_start_ns"]+self.duration_ms*1_000_000):
                raise AndroidError("Android stream final counts or lifecycle owner do not match its evidence")
            self.final = event
        else:
            raise AndroidError("Android stream emitted an unsupported event kind")
        self._events.write(json.dumps({"host_receipt_bounds_ns": [host_start, host_end], "event": event},
                                      sort_keys=True).encode()+b"\n")
        self._events.flush()
        return sample if kind == "sample" else None

    def poll(self, *, timeout_s: float = .1) -> list[StreamSample]:
        if not math.isfinite(timeout_s) or not 0 <= timeout_s <= .1:
            raise ValueError("stream poll wait must be between zero and 0.1 seconds")
        if self.receipt is not None:
            return []
        if self.device._clock_ns() > self._deadline_ns:
            self.errors.append("host_deadline_exceeded")
            raise AndroidError("Android stream exceeded its host deadline")
        rows = []
        try:
            item = self._queue.get(timeout=timeout_s)
        except queue.Empty:
            return rows
        while True:
            try:
                row = self._consume(*item)
                if row is not None:
                    rows.append(row)
            except AndroidError as exc:
                self.errors.append(str(exc))
                raise
            try:
                item = self._queue.get_nowait()
            except queue.Empty:
                return rows

    def finish(self):
        if self.receipt is not None:
            return self.receipt
        helper_stop = False
        try:
            self.poll(timeout_s=0)
        except AndroidError:
            pass
        if not self.done:
            self.errors.append("stopped_before_natural_completion")
            try:
                self.device.force_stop(OBSERVER_PACKAGE)
                helper_stop = True
            except AndroidError:
                self.errors.append("helper_force_stop_failed")
            self._process.terminate()
        try:
            returncode = self._process.wait(timeout=2)
        except subprocess.TimeoutExpired:
            self._process.kill()
            try:
                returncode = self._process.wait(timeout=2)
            except subprocess.TimeoutExpired:
                returncode = None
                self.errors.append("host_process_did_not_exit")
        self._reader.join(timeout=2)
        try:
            self.poll(timeout_s=0)
        except AndroidError:
            pass
        self.errors.extend(self._reader_errors)
        verified = False
        try:
            deadline = self.device._clock_ns()+int(self.device.timeout_s*1e9)
            verified = (self.device._boot_id(deadline) == self.boot_id
                        and self.device._observer_identity(deadline) == self.digest)
            if not verified:
                self.errors.append("boot_or_helper_identity_changed")
        except AndroidError:
            self.errors.append("post_stream_identity_unavailable")
        self._events.close()
        self.device._active_stream = None
        def artifact(path):
            data = path.read_bytes()
            return {"path": str(path), "size_bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}
        gaps = [b.device_start_ns-a.device_end_ns for a, b in zip(self.samples, self.samples[1:])]
        periods = [b.device_start_ns-a.device_start_ns for a, b in zip(self.samples, self.samples[1:])]
        cleanup = {"host_process_exited": returncode is not None, "reader_joined": not self._reader.is_alive(),
                   "helper_force_stop": helper_stop,
                   "normal_instrumentation_finish": self._instrumentation_code == -1 and returncode == 0}
        complete = (not self.errors and verified and all((cleanup["host_process_exited"], cleanup["reader_joined"],
                    cleanup["normal_instrumentation_finish"])) and self.final is not None
                    and self.final.get("completed") is True and self.final.get("reason") == "duration_elapsed")
        self.receipt = {"schema": 1, "request": self.request, "boot_id": self.boot_id,
                        "observer_apk_sha256": self.digest, "collection_complete": complete,
                        "identity_verified": verified, "header": self.header, "final": self.final,
                        "host_bounds_ns": [self._start_ns, self.device._clock_ns()],
                        "host_process_returncode": returncode, "instrumentation_code": self._instrumentation_code,
                        "raw_output": artifact(self._raw_path),
                        "events": artifact(self._event_path), "sample_count": len(self.samples),
                        "complete_count": sum(s.state == "complete" for s in self.samples),
                        "error_count": sum(s.state == "error" for s in self.samples),
                        "max_device_gap_ns": max(gaps, default=0),
                        "max_device_start_interval_ns": max(periods, default=0),
                        "max_observation_duration_ns": max((s.device_end_ns-s.device_start_ns for s in self.samples),default=0),
                        "cleanup": cleanup, "errors": list(self.errors)}
        path = self.directory/"stream-receipt.json"
        with path.open("x") as handle:
            json.dump(self.receipt, handle, sort_keys=True, indent=2)
            handle.write("\n")
        path.chmod(0o600)
        return self.receipt

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.finish()
