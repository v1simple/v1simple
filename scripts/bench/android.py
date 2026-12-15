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
OBSERVER_VERSION = "1.15"
OBSERVER_VERSION_CODE = "16"
OBSERVER_COMPONENT = OBSERVER_PACKAGE + "/.Observer"
CONTROL_COMPONENT = OBSERVER_PACKAGE + "/.Control"
STREAM_COMPONENT = OBSERVER_PACKAGE + "/.Stream"
POPUP_OBSERVER_COMPONENT = OBSERVER_PACKAGE + "/.PopupObserver"
POPUP_CONTROL_COMPONENT = OBSERVER_PACKAGE + "/.PopupControl"


class AndroidError(RuntimeError):
    """ADB admission, observation or semantic selection failed."""


class AndroidReadTimeout(AndroidError):
    """Timeout in a known observation command, never a UI control."""


class AndroidForegroundChangedBeforeControl(AndroidError):
    """The final foreground check changed before controller dispatch."""

    def __init__(self, snapshot: UiSnapshot, foreground: str, host_end_ns: int):
        self.snapshot = snapshot
        self.foreground = foreground
        self.host_end_ns = host_end_ns
        super().__init__("Android foreground changed before semantic control")


class AndroidControlTargetMissing(AndroidError):
    """The pre-dispatch snapshot contained no matching control."""

    def __init__(self, snapshot):
        self.snapshot = snapshot
        super().__init__("UI selector matched 0 nodes; expected exactly one")


class AndroidObservationError(AndroidError):
    """A failed read retains private raw evidence, without admitting its UI data."""

    def __init__(self, code: str, *, raw_xml: str | None, raw_observer_response: str,
                 receipt: Mapping):
        self.code = code
        self.raw_xml = raw_xml
        self.raw_observer_response = raw_observer_response
        self.observation_receipt = MappingProxyType(dict(receipt))
        super().__init__("Android observation failed: " + code)


class AndroidControlError(AndroidError):
    """A single controller invocation failed; it must never be redispatched."""

    def __init__(self, code: str, receipt: Mapping | None = None, *,
                 host_start_ns: int | None = None, host_end_ns: int | None = None,
                 snapshot: UiSnapshot | None = None, node: UiNode | None = None,
                 raw_control_response: str | None = None, raw_popup_xml: str | None = None,
                 raw_popup_observer_response: str | None = None):
        self.code = code
        self.control_receipt = MappingProxyType(dict(receipt or {}))
        self.input_method = self.control_receipt.get("input_method")
        self.host_start_ns = host_start_ns
        self.host_end_ns = host_end_ns
        self.snapshot = snapshot
        self.node = node
        self.raw_control_response = raw_control_response
        self.raw_popup_xml = raw_popup_xml
        self.raw_popup_observer_response = raw_popup_observer_response
        super().__init__("Android semantic control failed: " + code)


class AndroidObservationDeadline(AndroidError):
    """A fresh read could not start within its remaining observation budget."""

    def __init__(self, code: str):
        if code not in {"expired_first_read", "insufficient_observer_budget", "area_did_not_settle_before_hold", "target_did_not_settle_before_click"}:
            raise ValueError("unsupported Android observation deadline code")
        self.code = code
        self.observation_retries: tuple[dict[str, int | str], ...] = ()
        super().__init__("Android observation budget exhausted: " + code)


class AndroidObservationTransient(AndroidError):
    """A validated read missed a changing window; it contains no UI result."""

    def __init__(self, code: str, *, observer_apk_sha256: str | None = None,
                 raw_foreground_response: str | None = None):
        if code not in {"hierarchy_changed", "root_unavailable", "foreground_changed",
                        "foreground_unavailable", "foreground_ambiguous"}:
            raise ValueError("unsupported transient Android observation code")
        self.code = code
        self.boot_id: str | None = None
        self.observer_apk_sha256 = observer_apk_sha256
        self.raw_foreground_response = raw_foreground_response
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
    def checkable(self) -> bool:
        return self.attributes.get("checkable") == "true"

    @property
    def scrollable(self) -> bool:
        return self.attributes.get("scrollable") == "true"

    @property
    def action_ids(self) -> tuple[int, ...]:
        value = self.attributes.get("actions", "")
        if not value:
            return ()
        try:
            actions = tuple(int(item) for item in value.split(","))
            if any(item <= 0 for item in actions) or len(set(actions)) != len(actions):
                raise ValueError()
            return actions
        except ValueError as exc:
            raise AndroidError("invalid Android action metadata") from exc

    @property
    def range_info(self) -> Mapping | None:
        keys = ("range-type", "range-min", "range-max", "range-current")
        if not any(key in self.attributes for key in keys):
            return None
        try:
            result = {"type": int(self.attributes[keys[0]]),
                      **{name: float(self.attributes["range-" + name])
                         for name in ("min", "max", "current")}}
            if (result["type"] not in {0, 1, 2}
                    or not all(math.isfinite(result[name]) for name in ("min", "max", "current"))
                    or not result["min"] <= result["current"] <= result["max"]):
                raise ValueError()
            return MappingProxyType(result)
        except (ValueError, KeyError) as exc:
            raise AndroidError("invalid Android range metadata") from exc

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

    def select_unique(self, selector: Selector, *, before_control=False) -> UiNode:
        if all(value is None for value in vars(selector).values()):
            raise AndroidError("a UI selector must name an attribute")
        matches = [node for node in self.nodes if selector.matches(node)]
        if before_control and not matches:
            raise AndroidControlTargetMissing(self)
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
    raw_popup_xml: str | None = None
    raw_popup_observer_response: str | None = None
    raw_control_response: str | None = None
    after_snapshot: UiSnapshot | None = None


@dataclass(frozen=True)
class PopupSnapshot:
    anchor: UiSnapshot
    popup_nodes: tuple[UiNode, ...]
    popup_raw_xml: str
    metadata: Mapping
    inventory: tuple[dict, ...]
    request: str
    raw_observer_response: str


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
        if (bounds[2] < bounds[0] or bounds[3] < bounds[1]) and element.get("visible-to-user") != "false":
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
        except subprocess.TimeoutExpired:
            # Never include the command, serial or device output in the error.
            reads = {("cat", "/proc/sys/kernel/random/boot_id"): "boot identity",
                     ("cat", "/proc/uptime"): "uptime",
                     ("dumpsys", "activity", "activities"): "foreground activity",
                     ("pm", "path", OBSERVER_PACKAGE): "observer path"}
            stage = reads.get(tuple(args[1:])) if args[:1] == ["shell"] else None
            if args[:3] == ["shell", "am", "instrument"] and args[-1] == OBSERVER_COMPONENT:
                stage = "observer snapshot"
            if stage:
                raise AndroidReadTimeout(f"ADB {stage} timed out after {timeout:.3f}s") from None
            raise AndroidError(f"ADB command exceeded its deadline after {timeout:.3f}s") from None
        except OSError:
            raise AndroidError("ADB command failed to start") from None
        if result.returncode != 0:
            # Device output can contain private UI or identifiers; caller owns raw evidence.
            raise AndroidError(f"ADB command failed with exit status {result.returncode}")
        return result.stdout

    def _text(self, args: list[str], deadline_ns: int | None = None, *, strip: bool = True) -> str:
        try:
            value = self._run(args, deadline_ns=deadline_ns).decode("utf-8", errors="strict")
            return value.strip() if strip else value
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
        try:
            output = self._run(["shell", "dumpsys", "activity", "activities"],
                               deadline_ns=deadline_ns).decode("utf-8", errors="strict")
        except UnicodeDecodeError as exc:
            raise AndroidError("ADB returned invalid foreground UTF-8") from exc
        pattern = r"(?:mResumedActivity|topResumedActivity)\s*[:=]\s*ActivityRecord\{[^\n]*?\su\d+\s+([A-Za-z0-9_.$]+/[A-Za-z0-9_.$]+)"
        matches = re.findall(pattern, output)
        if len(set(matches)) != 1:
            rows = re.findall(r"(?m)^\s*(?:mResumedActivity|topResumedActivity)\s*[:=]\s*([^\n]*)", output)
            markers = re.findall(r"(?m)^.*(?:mResumedActivity|topResumedActivity).*$", output)
            if (len(output.encode("utf-8")) > 262144
                    or not re.search(r"(?m)^ACTIVITY MANAGER ACTIVITIES\b", output)
                    or len(markers) != len(rows)
                    or any(row.strip() != "null" and not re.search(pattern, "mResumedActivity: " + row)
                           for row in rows)):
                raise AndroidError("Android foreground activity dump has an unsupported or incomplete format")
            raise AndroidObservationTransient("foreground_ambiguous" if matches else "foreground_unavailable",
                                              raw_foreground_response=output)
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

    def process_state(self, package: str, *, deadline_ns: int | None = None) -> dict:
        """Read one PID or the exact empty pidof exit, without relaxing `_run`."""
        self._no_stream()
        package = _package(package)
        start = self._clock_ns()
        deadline = start + int(self.timeout_s * 1e9)
        if deadline_ns is not None:
            if type(deadline_ns) is not int:
                raise ValueError("Android process deadline must be integer monotonic nanoseconds")
            deadline = min(deadline, deadline_ns)
        boot = self._boot_id(deadline)
        remaining = (deadline - self._clock_ns()) / 1e9
        if remaining <= 0:
            raise AndroidError("Android process read exceeded its deadline")
        try:
            result = self._runner([self.adb, "-s", self.serial, "shell", "pidof", package],
                                  capture_output=True, check=False, timeout=min(self.timeout_s, remaining))
            stdout, stderr = result.stdout.decode("utf-8", errors="strict"), result.stderr.decode("utf-8", errors="strict")
        except (OSError, subprocess.TimeoutExpired, UnicodeDecodeError) as exc:
            raise AndroidError("Android process read failed or exceeded its deadline") from exc
        text = stdout.strip()
        if result.returncode == 0 and not stderr and re.fullmatch(r"[1-9][0-9]{0,9}", text) and int(text) <= 2147483647:
            pid = int(text)
        elif result.returncode == 1 and not stdout and not stderr:
            pid = None
        else:
            raise AndroidError("Android process result is unavailable or ambiguous")
        if self._boot_id(deadline) != boot:
            raise AndroidError("Android boot changed during process read")
        return {"package": package, "pid": pid, "returncode": result.returncode,
                "stdout": stdout, "stderr": stderr, "host_start_ns": start,
                "host_end_ns": self._clock_ns(), "boot_id": boot}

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
        deadline = self._clock_ns() + int(self.timeout_s * 1e9)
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
        host_start_ns = self._clock_ns()
        try:
            output = self._text(["shell", "am", "instrument", "-w", "-r", "-e", "request", request,
                                 "-e", "timeout_ms", str(min(5000, remaining_ms - 1000)),
                                 OBSERVER_COMPONENT], deadline_ns)
        except AndroidError:
            self.force_stop(OBSERVER_PACKAGE)
            raise
        host_end_ns = self._clock_ns()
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
                            "hierarchy_text_limit_exceeded", "hierarchy_changed", "observation_failed",
                            "invalid_range_metadata"}
            reason = fields["observer_error"] if fields["observer_error"] in known_errors else "unknown_error"
            if reason in {"hierarchy_changed", "root_unavailable"}:
                raise AndroidObservationTransient(reason, observer_apk_sha256=apk_sha256)
            raise AndroidError(f"Android observer could not complete a fresh hierarchy: {reason}")
        if not re.search(r"^INSTRUMENTATION_CODE:\s*-1\s*$", output, re.MULTILINE):
            raise AndroidError("Android observer did not complete successfully")
        xml = None
        receipt = {"request": request, "observer_apk_sha256": apk_sha256,
                   "observer_protocol": fields["observer_protocol"], "observer_version": fields["observer_version"],
                   "host_start_ns": host_start_ns, "host_end_ns": host_end_ns,
                   "ui_admitted": False}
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
            receipt.update(device_start_ns=start_ns, device_end_ns=end_ns, node_count=count)
            if len(parse_ui(xml)) != count:
                raise ValueError()
        except (AndroidError, ValueError, KeyError, binascii.Error) as exc:
            raise AndroidObservationError("invalid_hierarchy", raw_xml=xml,
                                          raw_observer_response=output, receipt=receipt) from exc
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
        admitted_boot = admitted_helper = None

        def admit_identity(boot, helper):
            nonlocal admitted_boot, admitted_helper
            if boot is None or (admitted_boot is not None and boot != admitted_boot):
                raise AndroidError("Android observation identity changed during fresh reads")
            admitted_boot = boot
            # An early foreground read has not inspected the helper. Unknown
            # evidence neither claims its hash nor replaces a known identity.
            if helper is not None:
                if admitted_helper is not None and helper != admitted_helper:
                    raise AndroidError("Android observation identity changed during fresh reads")
                admitted_helper = helper
        while True:
            read_start = self._clock_ns()
            try:
                snapshot = self._snapshot_once(deadline_ns=deadline)
            except AndroidObservationTransient as exc:
                admit_identity(exc.boot_id, exc.observer_apk_sha256)
                read_end = self._clock_ns()
                receipt = {"code": exc.code, "host_start_ns": read_start, "host_end_ns": read_end}
                if exc.raw_foreground_response is not None:
                    receipt["raw_foreground_response"] = exc.raw_foreground_response
                retries.append(receipt)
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
            admit_identity(snapshot.boot_id, snapshot.observer_apk_sha256)
            return replace(snapshot, observation_retries=tuple(retries))

    def _snapshot_once(self, *, deadline_ns: int) -> UiSnapshot:
        start = self._clock_ns()
        deadline = deadline_ns
        if deadline <= start:
            raise AndroidObservationDeadline("expired_first_read")
        remote = f"/sdcard/v1simple-ui-{uuid.uuid4().hex}.xml"
        boot_id = self._boot_id(deadline)
        observation_start = observation_end = None
        observer_sha256 = None
        remote_used = False
        try:
            uptime_before = self._uptime(deadline)
            foreground = self._foreground(deadline)
            if self.observation_backend == "observer":
                xml, observation_start, observation_end, observer_sha256 = self._observer_xml(deadline)
            else:
                remote_used = True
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
            if exc.observer_apk_sha256 is None:
                exc.observer_apk_sha256 = observer_sha256
            raise
        finally:
            # Cleanup has its own bounded allowance, even when observation timed out.
            if remote_used:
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
        """Dispatch one explicit ADB hold; completion does not prove delivery."""
        return self._adb_hold(selector, duration_ms=duration_ms, clickable_ancestor=clickable_ancestor)

    def area_long_press(self, selector: Selector, *, context: tuple[Selector, ...],
                        duration_ms: int = 900, snapshot_ready: Callable[[UiSnapshot], bool] | None = None,
                        deadline_ns: int | None = None) -> ActionResult:
        """Explicitly hold a positively identified noninteractive view area once.

        This is for a known touch-listener area, not an accessibility action or
        an automatic fallback. Positive surrounding text must independently
        identify the current screen; the caller must observe the expected result.
        """
        if (self.observation_backend != "observer" or type(duration_ms) is not int or duration_ms != 900
                or not isinstance(context, tuple) or not 2 <= len(context) <= 8
                or not isinstance(selector, Selector) or not selector.package or not selector.resource_id
                or not selector.class_name or selector.visible is not True):
            raise ValueError("area hold requires the observer, an explicit visible target, context and 900 ms")
        if any(not isinstance(item, Selector) or item.package != selector.package
               or not item.resource_id or not isinstance(item.text, str) or not item.text.strip()
               or item.visible is not True for item in context):
            raise ValueError("area hold context requires explicit same-package IDs and positive visible text")
        return self._adb_hold(selector, duration_ms=duration_ms, clickable_ancestor=False, area_context=context,
                              snapshot_ready=snapshot_ready, deadline_ns=deadline_ns)

    def validated_area_double_tap(self, selector: Selector, *, context: tuple[Selector, ...],
                                  deadline_ns: int | None = None) -> ActionResult:
        """Natively revalidate a noninteractive area, then attempt one double tap.

        This explicit route never falls back to separate shell taps. The native
        controller refuses a late second tap and retains all event attempts.
        Acceptance records input injection, not the application's result.
        """
        self._area_arguments(selector, context)
        return self._semantic_action(selector, "validated_area_double_tap", context=context, deadline_ns=deadline_ns)

    @staticmethod
    def _area_arguments(selector: Selector, context: tuple[Selector, ...]) -> None:
        if (not isinstance(context, tuple) or not 2 <= len(context) <= 8
                or not isinstance(selector, Selector) or not selector.package or not selector.resource_id
                or not selector.class_name or selector.visible is not True
                or any(not isinstance(item, Selector) or item.package != selector.package
                       or not item.resource_id or not isinstance(item.text, str) or not item.text.strip()
                       or item.visible is not True for item in context)):
            raise ValueError("area input requires an explicit visible target and positive same-package context")

    def _area_context(self, snapshot: UiSnapshot, node: UiNode, selector: Selector,
                      context: tuple[Selector, ...]) -> tuple[UiNode, list[dict]]:
        self._area_arguments(selector, context)
        classes = {"android.widget.LinearLayout", "android.widget.RelativeLayout", "android.widget.FrameLayout",
                   "android.view.ViewGroup", "androidx.constraintlayout.widget.ConstraintLayout"}
        root = snapshot.nodes[0]

        def inside(item):
            return (item.package == node.package and item.enabled and item.visible
                    and item.attributes.get("visible-to-user") == "true"
                    and item.attributes.get("password") != "true"
                    and root.bounds[0] <= item.bounds[0] < item.bounds[2] <= root.bounds[2]
                    and root.bounds[1] <= item.bounds[1] < item.bounds[3] <= root.bounds[3])

        if (node.class_name not in classes or node.class_name != selector.class_name
                or not node.resource_id.startswith(node.package + ":id/")
                or node.clickable or node.long_clickable or 16 in node.action_ids or 32 in node.action_ids
                or not inside(node) or not inside(root)):
            raise AndroidError("area target is not the selected noninteractive view group")
        context_nodes = [snapshot.select_unique(item) for item in context]
        if (len({id(item) for item in context_nodes}) != len(context_nodes)
                or any(item is node or not inside(item) for item in context_nodes)):
            raise AndroidError("area context is hidden, foreign, ambiguous or outside this root")
        return root, [{"selector": {key: value for key, value in vars(selected).items() if value is not None},
                       "description": self._control_description(item)}
                      for selected, item in zip(context, context_nodes)]

    def _adb_hold(self, selector: Selector, *, duration_ms: int, clickable_ancestor: bool,
                  area_context: tuple[Selector, ...] | None = None,
                  snapshot_ready: Callable[[UiSnapshot], bool] | None = None,
                  deadline_ns: int | None = None) -> ActionResult:
        if type(duration_ms) is not int or not 1 <= duration_ms <= 5000:
            raise ValueError("UI long press must last from 1 to 5000 integer milliseconds")
        deadline = self._clock_ns() + int(self.timeout_s * 1e9)
        if deadline_ns is not None:
            deadline = deadline_ns if snapshot_ready is not None else min(deadline, deadline_ns)
        snapshot = self.snapshot(deadline_ns=deadline)
        while snapshot_ready is not None and not snapshot_ready(snapshot):
            if self._clock_ns() + duration_ms * 1_000_000 >= deadline:
                raise AndroidObservationDeadline("area_did_not_settle_before_hold")
            snapshot = self.snapshot(deadline_ns=deadline)
        deadline = min(deadline, self._clock_ns() + int(self.timeout_s * 1e9))
        anchor = node = snapshot.select_unique(selector)
        seen = set()
        while clickable_ancestor and not (node.clickable or node.long_clickable) and node.parent_index is not None:
            if len(seen) >= 16 or node.parent_index in seen or not node.enabled or not node.visible:
                raise AndroidError("long press ancestor is hidden, disabled or unbounded")
            seen.add(node.parent_index)
            parent = snapshot.nodes[node.parent_index]
            if parent.package != anchor.package:
                raise AndroidError("long press ancestor is outside the selected package")
            node = parent
        if (not node.package or not node.enabled or not node.visible
                or (area_context is None and not (node.clickable or node.long_clickable))
                or node.attributes.get("password") == "true" or node.bounds[0] < 0 or node.bounds[1] < 0
                or node.bounds[2] <= node.bounds[0] or node.bounds[3] <= node.bounds[1]
                or not snapshot.foreground_activity.startswith(node.package + "/")):
            raise AndroidError("long press target is not a visible enabled foreground area")
        area_receipt = {}
        if area_context is not None:
            root, records = self._area_context(snapshot, node, selector, area_context)
            encoded = json.dumps(records, sort_keys=True, allow_nan=False).encode("utf-8")
            if len(encoded) > 32768:
                raise AndroidError("area hold context exceeds its evidence limit")
            area_receipt = {"target_role": "noninteractive_area", "context_count": len(records),
                            "context_base64": base64.b64encode(encoded).decode("ascii"),
                            "area_root_bounds": root.attributes["bounds"]}
        if (self._boot_id(deadline) != snapshot.boot_id or self._foreground(deadline) != snapshot.foreground_activity):
            raise AndroidError("Android session changed before long press")
        digest = None
        if self.observation_backend == "observer":
            digest = self._observer_identity(deadline)
            if digest != snapshot.observer_apk_sha256:
                raise AndroidError("Android helper changed before long press")
        start = self._clock_ns()
        if deadline - start <= duration_ms * 1_000_000:
            raise AndroidError("Android long press deadline expired before dispatch")
        x, y = node.center
        input_method = "adb_area_long_press" if area_context is not None else "adb_long_press"
        receipt = {"receipt_kind": "adb_command", "input_method": input_method, "control_action": input_method,
            "transport_outcome": "uncertain", "action_attempted": True, "command_completed": False,
            "hold_ms": duration_ms, "center_x": x, "center_y": y, "boot_id": snapshot.boot_id,
            "foreground_activity": snapshot.foreground_activity, "observation_backend": self.observation_backend,
            "host_start_ns": start, "target_source": "fresh_ui_snapshot"}
        receipt.update(area_receipt)
        receipt.update({"target_" + key.replace("-", "_"): value
                        for key,value in self._control_description(node).items()})
        if digest is not None:
            receipt["observer_apk_sha256"] = digest
        try:
            self._run(["shell", "input", "swipe", str(x), str(y), str(x), str(y), str(duration_ms)],
                      deadline_ns=deadline)
        except AndroidError as exc:
            end = self._clock_ns()
            receipt["host_end_ns"] = end
            raise AndroidControlError("uncertain_" + input_method, receipt, host_start_ns=start, host_end_ns=end,
                                      snapshot=snapshot, node=node) from exc
        end = self._clock_ns()
        receipt.update(host_end_ns=end, transport_outcome="command_completed", command_completed=True)
        return ActionResult(start, end, snapshot, node, anchor, snapshot.observation_retries,
                            input_method, MappingProxyType(receipt))

    def semantic_long_click(self, selector: Selector, *, clickable_ancestor: bool = False,
                            snapshot_ready: Callable[[UiSnapshot], bool] | None = None) -> ActionResult:
        """Invoke ACTION_LONG_CLICK once, optionally on its nearest capable ancestor."""
        return self._semantic_action(selector, "long_click", clickable_ancestor=clickable_ancestor,
                                     snapshot_ready=snapshot_ready)

    def semantic_click(self, selector: Selector, *, clickable_ancestor: bool = False,
                       expected_checked: bool | None = None, checkable_target: bool = False,
                       context: tuple[Selector, ...] = (), checkable_selector: Selector | None = None,
                       context_mode: str = "positive_context", snapshot_ready: Callable[[UiSnapshot], bool] | None = None,
                       deadline_ns: int | None = None) -> ActionResult:
        """Click once, optionally resolving an ancestor and a checked row guard.

        A checked guard is the sole checkable node in the nearest ancestor
        subtree containing one. Hidden, disabled or ambiguous guards are rejected.
        """
        return self._semantic_action(selector, "click", clickable_ancestor=clickable_ancestor,
                                     expected_checked=expected_checked, checkable_target=checkable_target,
                                     context=context, checkable_selector=checkable_selector, context_mode=context_mode,
                                     snapshot_ready=snapshot_ready, deadline_ns=deadline_ns)

    def validated_touch(self, selector: Selector, *, expected_checked: bool,
                        context: tuple[Selector, ...]) -> ActionResult:
        """Touch one checked-list choice using a natively revalidated target.

        Context must contain the positive dialog title and every choice, with
        one currently checked choice. This is explicit input, never a fallback.
        """
        if type(expected_checked) is not bool or not isinstance(context, tuple) or not 3 <= len(context) <= 17:
            raise ValueError("validated touch requires a boolean and explicit title/choice selector context")
        if any(not isinstance(item, Selector) for item in context):
            raise ValueError("validated touch context must contain selectors")
        return self._semantic_action(selector, "validated_touch", expected_checked=expected_checked, context=context)

    def semantic_set_progress(self, selector: Selector, value: float) -> ActionResult:
        """Invoke advertised ACTION_SET_PROGRESS once with a checked range value."""
        if type(value) not in {int, float} or not math.isfinite(value):
            raise ValueError("Android progress must be a finite number")
        return self._semantic_action(selector, "set_progress", value=float(value))

    def semantic_set_text(self, selector: Selector, text: str, *, context: tuple[Selector, ...]) -> ActionResult:
        """Set one directly observed editable field once; admission is not readback.

        This initial numeric-editor route accepts bounded printable ASCII only.
        The exact original text and positive surrounding context are revalidated
        natively before ACTION_SET_TEXT. No typing or gesture fallback exists.
        """
        if (not isinstance(text, str) or not 1 <= len(text) <= 128
                or any(not 0x20 <= ord(char) <= 0x7e for char in text)
                or not isinstance(selector, Selector) or selector.class_name != "android.widget.EditText"
                or not isinstance(selector.text, str) or not selector.text
                or text == selector.text or not context):
            raise ValueError("set text requires its exact original EditText, printable replacement and positive context")
        return self._semantic_action(selector, "set_text", replacement_text=text, context=context)

    def semantic_scroll(self, selector: Selector, *, direction: str) -> ActionResult:
        """Invoke one advertised forward or backward accessibility scroll."""
        if direction not in {"forward", "backward"}:
            raise ValueError("Android scroll direction must be forward or backward")
        return self._semantic_action(selector, "scroll_" + direction)

    def semantic_show_on_screen(self, selector: Selector, *, scroll_ancestor: Selector) -> ActionResult:
        """Request one logical checkable node's reveal, then verify unchanged state.

        This layout action never clicks or changes a value. Its result requires
        a fresh visible target and the complete original checked-state inventory.
        """
        if (not isinstance(selector, Selector) or not selector.package or not selector.resource_id
                or not selector.resource_id.startswith(selector.package + ":id/")
                or selector.class_name not in {"android.widget.CheckBox", "android.widget.RadioButton"}
                or type(selector.checked) is not bool or type(selector.visible) is not bool
                or selector.enabled is not True or not isinstance(scroll_ancestor, Selector)
                or scroll_ancestor.package != selector.package or not scroll_ancestor.resource_id
                or not scroll_ancestor.resource_id.startswith(selector.package + ":id/")
                or scroll_ancestor.class_name != "android.widget.ScrollView"
                or scroll_ancestor.visible is not True or scroll_ancestor.enabled is not True
                or {key for key, item in vars(scroll_ancestor).items() if item is not None}
                    != {"package", "resource_id", "class_name", "visible", "enabled"}):
            raise ValueError("show on screen requires an exact checked node and visible owned ScrollView")
        return self._semantic_action(selector, "show_on_screen", expected_checked=selector.checked,
                                     show_scroll_ancestor=scroll_ancestor)

    @staticmethod
    def _checked_inventory(snapshot: UiSnapshot, package: str) -> tuple:
        values = []
        for node in snapshot.nodes:
            if not node.checkable:
                continue
            if (node.package != package or not node.resource_id or not node.class_name
                    or node.attributes.get("checked") not in {"true", "false"}):
                raise AndroidError("show on screen has an unreadable checked-state inventory")
            values.append((node.package, node.resource_id, node.class_name, node.checked))
        if not values or len({item[:3] for item in values}) != len(values):
            raise AndroidError("show on screen has an ambiguous checked-state inventory")
        return tuple(sorted(values))

    @staticmethod
    def _show_path(snapshot: UiSnapshot, anchor: UiNode, scroller: UiNode) -> list[UiNode]:
        path, seen = [anchor], {id(anchor)}
        while path[-1] is not scroller:
            current = path[-1]
            if (len(path) >= 16 or current.parent_index is None
                    or current is not anchor and current.class_name == "android.widget.ScrollView"):
                raise AndroidError("show on screen must use its bounded nearest ScrollView")
            parent = snapshot.nodes[current.parent_index]
            if (id(parent) in seen or parent.package != anchor.package or not parent.enabled
                    or parent.attributes.get("password") != "false"):
                raise AndroidError("show on screen logical ancestry changed")
            path.append(parent)
            seen.add(id(parent))
        return path

    @staticmethod
    def _control_description(node: UiNode) -> dict[str, str]:
        return {key: node.attributes.get(key, "") for key in
                ("package", "resource-id", "text", "content-desc", "class", "bounds")}

    def _semantic_action(self, selector: Selector, action: str, *, clickable_ancestor: bool = False,
                         expected_checked: bool | None = None, value: float | None = None,
                         checkable_target: bool = False, context: tuple[Selector, ...] = (),
                         replacement_text: str | None = None, checkable_selector: Selector | None = None,
                         context_mode: str = "positive_context", show_scroll_ancestor: Selector | None = None,
                         snapshot_ready: Callable[[UiSnapshot], bool] | None = None, deadline_ns: int | None = None) -> ActionResult:
        """One explicit semantic action, with no retries after dispatch."""
        action_id = {"click": 16, "long_click": 32, "set_progress": 16908349, "set_text": 2097152,
                     "scroll_forward": 4096, "scroll_backward": 8192, "show_on_screen": 16908342, "validated_touch": 0,
                     "validated_area_double_tap": 0}.get(action)
        if action_id is None or (clickable_ancestor and action not in {"click", "long_click"}):
            raise ValueError("unsupported Android semantic action")
        show_on_screen = action == "show_on_screen"
        if (show_on_screen != (show_scroll_ancestor is not None)
                or show_on_screen and (clickable_ancestor or checkable_target or context or checkable_selector is not None
                                      or replacement_text is not None or value is not None or context_mode != "positive_context")):
            raise ValueError("show on screen has no value, click, context or alternate target")
        if expected_checked is not None and (type(expected_checked) is not bool or action not in {"click", "validated_touch", "show_on_screen"}):
            raise ValueError("a checked guard requires a boolean and a click or validated touch")
        if type(checkable_target) is not bool or (checkable_target and (action != "click" or expected_checked is None)):
            raise ValueError("a checkable action target requires an explicit click and expected checked state")
        row_checked = checkable_selector is not None
        if row_checked and (action != "click" or not checkable_target or expected_checked is None
                or clickable_ancestor or context or not isinstance(selector, Selector)
                or not selector.package or not selector.resource_id or not selector.text or not selector.text.strip()
                or selector.class_name != "android.widget.TextView" or selector.visible is not True or selector.enabled is not True
                or not isinstance(checkable_selector, Selector) or checkable_selector.package != selector.package
                or not checkable_selector.resource_id or checkable_selector.class_name not in {"android.widget.Switch", "android.widget.CheckBox"}
                or checkable_selector.checked is not expected_checked or checkable_selector.visible is not True
                or checkable_selector.enabled is not True or checkable_selector.clickable is not True):
            raise ValueError("same-row click requires a positive exact title and explicit checked target selector")
        if not isinstance(context, tuple):
            raise ValueError("semantic input context must be an explicit selector tuple")
        if type(context_mode) is not str or context_mode not in {"positive_context", "checked_context"}:
            raise ValueError("unsupported semantic context mode")
        checked_context = context_mode == "checked_context"
        if checked_context and (action != "click" or not context or row_checked):
            raise ValueError("checked context belongs only to a direct contextual click")
        if action == "set_text" and (not isinstance(replacement_text, str)
                or not 1 <= len(replacement_text) <= 128
                or any(not 0x20 <= ord(char) <= 0x7e for char in replacement_text)
                or not context):
            raise ValueError("set text requires its exact bounded replacement and positive context")
        if action != "set_text" and replacement_text is not None:
            raise ValueError("replacement text belongs only to ACTION_SET_TEXT")
        contextual_click = action in {"click", "set_text"} and bool(context)
        if contextual_click and (not isinstance(context, tuple) or not 2 <= len(context) <= 8
                or clickable_ancestor or expected_checked is not None or checkable_target
                or not isinstance(selector, Selector) or not selector.package or not selector.resource_id
                or not isinstance(selector.text, str) or not selector.text.strip() or selector.visible is not True
                or any(not isinstance(item, Selector) or item.package != selector.package or not item.resource_id
                       or not isinstance(item.text, str) or item.visible is not True
                       or (not checked_context and not item.text.strip()) for item in context)):
            raise ValueError("contextual click requires a direct positive target and explicit same-package visible text context")
        if checked_context:
            blanks = [item for item in context if item.text == ""]
            if (len(context) != 5 or len(blanks) != 1
                    or any(not item.text.strip() for item in context if item not in blanks)
                    or blanks[0].class_name != "android.widget.CheckBox"
                    or type(blanks[0].checked) is not bool or blanks[0].enabled is not True):
                raise ValueError("checked context requires one explicit blank CheckBox and four positive anchors")
        input_method = action if action.startswith("validated_") else "semantic_" + action
        if self.observation_backend != "observer":
            raise AndroidError("semantic control requires the explicit observer backend")
        deadline = self._clock_ns() + int(self.timeout_s * 1e9)
        if deadline_ns is not None:
            deadline = min(deadline, deadline_ns) if snapshot_ready is None else deadline_ns
        if action == "set_text" or row_checked or checked_context or show_on_screen:
            try:
                sdk = int(self._text(["shell", "getprop", "ro.build.version.sdk"], deadline))
            except ValueError as exc:
                raise AndroidError("semantic operation needs an observed supported Android SDK") from exc
            if sdk < 34:
                raise AndroidError("semantic freshness requires Android API34 or later")
        snapshot = self.snapshot(deadline_ns=deadline)
        if snapshot_ready is not None:
            while not snapshot_ready(snapshot):
                if self._clock_ns() >= deadline:
                    raise AndroidObservationDeadline("target_did_not_settle_before_click")
                snapshot = self.snapshot(deadline_ns=deadline)
            if self._clock_ns() >= deadline:
                raise AndroidObservationDeadline("target_did_not_settle_before_click")
            # Bound the controller exchange independently of the allowed observation window.
            deadline = min(deadline, self._clock_ns() + int(self.timeout_s * 1e9))
        anchor = snapshot.select_unique(selector, before_control=True)
        path = [anchor]

        def valid_node(item: UiNode) -> bool:
            return (item.enabled and item.visible and item.package == anchor.package
                    and item.bounds[0] >= 0 and item.bounds[1] >= 0
                    and item.bounds[2] > item.bounds[0] and item.bounds[3] > item.bounds[1]
                    and item.attributes.get("password") != "true")

        def append_parent() -> None:
            current = path[-1]
            if len(path) > 16 or current.parent_index is None:
                raise AndroidError("semantic target has no bounded actionable ancestor or checked guard")
            parent = snapshot.nodes[current.parent_index]
            if parent in path or not valid_node(parent):
                raise AndroidError("semantic target ancestor is invalid")
            path.append(parent)

        if not anchor.package or not anchor.resource_id or not show_on_screen and not valid_node(anchor):
            raise AndroidError("selected UI node is not a visible enabled semantic action target")
        show_root = None
        checked_before = None
        if show_on_screen:
            if (not anchor.enabled or not anchor.checkable or anchor.checked is not expected_checked
                    or anchor.attributes.get("checked") not in {"true", "false"}
                    or 16908342 not in anchor.action_ids or anchor.attributes.get("password") != "false"):
                raise AndroidError("show on screen target is not the exact advertised checkable node")
            scroller = snapshot.select_unique(show_scroll_ancestor)
            if not valid_node(scroller) or not scroller.scrollable:
                raise AndroidError("show on screen has no visible owned scroll ancestor")
            path = self._show_path(snapshot, anchor, scroller)
            roots = [item for item in snapshot.nodes if item.parent_index is None]
            if len(roots) != 1 or not valid_node(roots[0]):
                raise AndroidError("show on screen requires one visible foreground root")
            show_root = self._control_description(roots[0])
            checked_before = self._checked_inventory(snapshot, anchor.package)
        required_flag = "clickable" if action == "click" else "long_clickable"
        while clickable_ancestor and not getattr(path[-1], required_flag):
            append_parent()
        node = anchor if show_on_screen else path[-1]
        target_steps = 0 if show_on_screen else len(path) - 1
        if action in {"click", "long_click"} and not checkable_target and not getattr(node, required_flag):
            raise AndroidError("selected UI node is not an enabled semantic action target")
        if action == "long_click" and clickable_ancestor and 32 not in node.action_ids:
            raise AndroidError("long-click ancestor does not advertise ACTION_LONG_CLICK")
        if action == "click" and contextual_click and 16 not in node.action_ids:
            raise AndroidError("contextual click target does not advertise ACTION_CLICK")
        if action.startswith("scroll_") and not node.scrollable:
            raise AndroidError("selected UI node is not scrollable")
        # Rich action metadata is mandatory for the newly supported operations.
        if action in {"set_progress", "set_text", "scroll_forward", "scroll_backward"} and action_id not in node.action_ids:
            raise AndroidError("selected UI node does not advertise the requested action")
        if action == "set_text" and (node.class_name != "android.widget.EditText"
                or selector.class_name != "android.widget.EditText" or selector.text != node.text
                or replacement_text == node.text or node.attributes.get("password") != "false"
                or node.checkable):
            raise AndroidError("set text needs a direct nonpassword original editable field")
        range_info = dict(node.range_info) if node.range_info is not None else None
        if action == "set_progress" and (range_info is None or value is None
                or not range_info["min"] <= value <= range_info["max"]
                or (range_info["type"] == 0 and value != int(value))):
            raise AndroidError("Android progress is outside the current supported range")
        guard = None
        guard_steps = None
        row_records = []
        row_root = None
        if row_checked:
            # An exact row name admits only its NEAREST TableRow; no target
            # elsewhere in the table can compensate for a missing descendant.
            while path[-1].class_name != "android.widget.TableRow":
                if path[-1].scrollable or path[-1].parent_index is None:
                    raise AndroidError("same-row target has no bounded nearest TableRow")
                append_parent()
            scope = path[-1]
            guard_steps = len(path)-1
            def nearest_row(item):
                seen = set()
                for _ in range(129):
                    if item.class_name == "android.widget.TableRow":
                        return item
                    if id(item) in seen or item.parent_index is None or item.scrollable or not valid_node(item):
                        return None
                    seen.add(id(item)); item = snapshot.nodes[item.parent_index]
                return None
            guards = []
            for item in snapshot.nodes:
                if not item.checkable:
                    continue
                cursor = item
                for _ in range(129):
                    if cursor is scope:
                        if (nearest_row(item) is not scope or not valid_node(item) or not item.resource_id
                                or item.attributes.get("checked") not in {"true", "false"}):
                            raise AndroidError("same-row checkable set is invalid, nested or changed")
                        row_records.append({"description": self._control_description(item), "checked": item.checked})
                        if checkable_selector.matches(item):
                            guards.append(item)
                        break
                    if cursor.parent_index is None:
                        break
                    cursor = snapshot.nodes[cursor.parent_index]
            if not 1 <= len(row_records) <= 8 or len(guards) != 1 or guards[0].checked is not expected_checked:
                raise AndroidError("same-row target is absent, duplicated or changed")
            guard = guards[0]
            root = snapshot.nodes[0]
            if not valid_node(root):
                raise AndroidError("same-row foreground root is invalid")
            row_root = self._control_description(root)
        elif expected_checked is not None and not show_on_screen:
            # Search the nearest subtree, not an arbitrary same-ID switch elsewhere.
            for depth in range(17):
                while len(path) <= depth:
                    append_parent()
                scope = path[depth]
                if depth > 0 and (scope.scrollable or scope.parent_index is None):
                    raise AndroidError("semantic checked guard crosses its row or window boundary")
                guards = []
                for item in snapshot.nodes:
                    if not item.checkable:
                        continue
                    cursor = item
                    for _ in range(129):
                        if cursor is scope:
                            guards.append(item)
                            break
                        if cursor.parent_index is None:
                            break
                        cursor = snapshot.nodes[cursor.parent_index]
                if guards:
                    if (len(guards) != 1 or not valid_node(guards[0])
                            or guards[0].attributes.get("checked") not in {"true", "false"}
                            or guards[0].checked is not expected_checked):
                        raise AndroidError("semantic checked guard is ambiguous, invalid or changed")
                    guard, guard_steps = guards[0], depth
                    break
                if scope.parent_index is None:
                    raise AndroidError("semantic checked guard is unavailable")
            if guard is None:
                raise AndroidError("semantic checked guard exceeds the ancestor limit")
        if checkable_target:
            node = guard
            if node is None or not node.clickable or 16 not in node.action_ids:
                raise AndroidError("checked row guard is not an advertised clickable target")
        choice_parent = None
        context_records = []
        area_root = None
        context_root = None
        if contextual_click:
            root = snapshot.nodes[0]
            context_nodes = [snapshot.select_unique(item) for item in context]
            if (not valid_node(root) or len({id(item) for item in context_nodes}) != len(context_nodes)
                    or sum(item is not anchor for item in context_nodes) < 2
                    or any(not valid_node(item) or item.attributes.get("visible-to-user") != "true"
                           or not root.bounds[0] <= item.bounds[0] < item.bounds[2] <= root.bounds[2]
                           or not root.bounds[1] <= item.bounds[1] < item.bounds[3] <= root.bounds[3]
                           for item in [anchor, *context_nodes])):
                raise AndroidError("contextual click lacks unique visible context inside the foreground root")
            context_root = self._control_description(root)
            context_records = [{"description": self._control_description(item),
                                "selector": {key: val for key, val in vars(selected).items() if val is not None},
                                "checkable": item.checkable, "checked": item.checked}
                               for item, selected in zip(context_nodes, context)]
            if checked_context:
                blank = context_nodes[context.index(blanks[0])]
                if (any(item is anchor for item in context_nodes) or not blank.checkable
                        or blank.class_name != "android.widget.CheckBox" or blank.text != ""
                        or blank.attributes.get("checked") not in {"true", "false"}
                        or blank.checked is not blanks[0].checked):
                    raise AndroidError("checked context lacks its actual unique blank CheckBox and four other anchors")
        if action == "validated_area_double_tap":
            root, records = self._area_context(snapshot, node, selector, context)
            area_root = self._control_description(root)
            context_records = [dict(item, checkable=snapshot.select_unique(selected).checkable,
                                    checked=snapshot.select_unique(selected).checked)
                               for item, selected in zip(records, context)]
        if action == "validated_touch":
            if (not anchor.checkable or anchor.attributes.get("checked") not in {"true", "false"}
                    or anchor.parent_index is None or guard is not anchor):
                raise AndroidError("validated touch requires an explicit checkable choice")
            parent = snapshot.nodes[anchor.parent_index]
            if parent.class_name != "android.widget.ListView" or not valid_node(parent):
                raise AndroidError("validated touch requires a visible ListView choice parent")
            context_nodes = [snapshot.select_unique(item) for item in context]
            if len({id(item) for item in context_nodes}) != len(context_nodes) or any(not valid_node(item) for item in context_nodes):
                raise AndroidError("validated touch context is ambiguous, hidden or foreign")
            choices = []
            for item in snapshot.nodes:
                if not item.checkable:
                    continue
                cursor = item
                for _ in range(129):
                    if cursor is parent:
                        choices.append(item)
                        break
                    if cursor.parent_index is None:
                        break
                    cursor = snapshot.nodes[cursor.parent_index]
            checkable_context = [item for item in context_nodes if item.checkable]
            if (not 2 <= len(choices) <= 16 or {id(item) for item in choices} != {id(item) for item in checkable_context}
                    or sum(item.checked for item in choices) != 1
                    or any(not valid_node(item) or item.attributes.get("checked") not in {"true", "false"}
                           for item in choices)
                    or not any(not item.checkable and item.text for item in context_nodes)):
                raise AndroidError("validated touch context is not the complete positive choice set and title")
            choice_parent = self._control_description(parent)
            for item, context_selector in zip(context_nodes, context):
                context_records.append({"description": self._control_description(item),
                                        "selector": {key: val for key, val in vars(context_selector).items() if val is not None},
                                        "checkable": item.checkable, "checked": item.checked})
        target_role = "noninteractive_area" if area_root else "choice" if action == "validated_touch" else "checkable" if checkable_target else (
            "ancestor" if target_steps else "anchor")
        target = self._control_description(node)
        payload = {"path": [self._control_description(item) for item in path],
                   "selector": {key: item for key, item in vars(selector).items() if item is not None},
                   "target_steps": target_steps, "clickable_ancestor": clickable_ancestor,
                   "expected_checked": expected_checked, "guard_steps": guard_steps,
                   "guard": self._control_description(guard) if guard is not None else None,
                   "value": value, "range": range_info if action == "set_progress" else None,
                   "checkable_target": checkable_target, "context": context_records, "choice_parent": choice_parent}
        if show_on_screen:
            payload["guard_steps"] = -1
            payload["show_scroll_selector"] = {key: item for key, item in vars(show_scroll_ancestor).items() if item is not None}
            payload["show_scroll_selector"]["scrollable"] = True
            payload["show_root"] = show_root
        if row_checked:
            payload["row_target_selector"] = {key: val for key,val in vars(checkable_selector).items() if val is not None}
            payload["row_checkables"] = row_records
            payload["row_root"] = row_root
        if area_root is not None:
            payload["area_root"] = area_root
        if context_root is not None:
            payload["context_root"] = context_root
        if checked_context:
            payload["context_mode"] = context_mode
        if action == "set_text":
            payload["replacement_text"] = replacement_text
        if not snapshot.foreground_activity.startswith(node.package + "/"):
            raise AndroidError("semantic control target is outside the foreground package")
        if self._boot_id(deadline) != snapshot.boot_id:
            raise AndroidError("Android session changed before semantic control")
        # A transient empty dumpsys here is still before the controller call.
        # Re-read once under the same deadline. The native controller will
        # independently resolve the entire target again before acting.
        pre_input_retries = snapshot.observation_retries
        read_start = self._clock_ns()
        try:
            foreground = self._foreground(deadline)
        except AndroidObservationTransient as exc:
            if exc.code != "foreground_unavailable" or action != "click":
                raise
            attempt = {"code": exc.code, "host_start_ns": read_start, "host_end_ns": self._clock_ns(),
                       "raw_foreground_response": exc.raw_foreground_response, "stage": "before_dispatch"}
            pre_input_retries = (*pre_input_retries, attempt)
            foreground = self._foreground(deadline)
            if self._boot_id(deadline) != snapshot.boot_id:
                raise AndroidError("Android session changed before semantic control")
        if foreground != snapshot.foreground_activity:
            raise AndroidForegroundChangedBeforeControl(snapshot, foreground, self._clock_ns())
        digest = self._observer_identity(deadline)
        if digest != snapshot.observer_apk_sha256:
            raise AndroidError("Android helper identity changed before semantic control")
        uptime_before = self._uptime(deadline)
        request = uuid.uuid4().hex
        remaining_ms = (deadline - self._clock_ns()) // 1_000_000
        if remaining_ms < 1100:
            raise AndroidError("Android control deadline expired before dispatch")
        encoded = base64.b64encode(json.dumps(payload, ensure_ascii=True, allow_nan=False).encode()).decode()
        if len(encoded) > 65536:
            raise AndroidError("Android semantic target exceeds the control argument limit")
        start = self._clock_ns()
        end = None
        output = None
        request_receipt = {"request": request, "input_method": input_method, "control_action": action,
                           "observer_apk_sha256": digest, "response_admitted": False,
                           "request_target_base64": encoded, "target_steps": target_steps, "target_role": target_role}
        for key, item in (("guard_steps", guard_steps), ("expected_checked", expected_checked),
                          ("requested_value", payload["value"])):
            if item is not None:
                request_receipt[key] = item

        if action == "set_text":
            request_receipt["requested_text"] = replacement_text

        def failure(code: str, admitted: dict | None = None) -> AndroidControlError:
            receipt = dict(request_receipt)
            if admitted is not None:
                receipt.update(admitted, response_admitted=True)
            return AndroidControlError(code, receipt, host_start_ns=start,
                                       host_end_ns=end if end is not None else self._clock_ns(),
                                       snapshot=snapshot, node=node, raw_control_response=output)

        try:
            output = self._text(["shell", "am", "instrument", "-w", "-r", "-e", "request", request,
                                 "-e", "timeout_ms", str(min(5000, remaining_ms - 1000)),
                                 "-e", "action", action,
                                 "-e", "control_protocol", "4",
                                 "-e", "target_base64", encoded, CONTROL_COMPONENT], deadline, strip=False)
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
        receipt = dict(request_receipt, **fields)
        if (fields.get("request") != request or fields.get("control_protocol") != "4"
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
            if len(data) > 65536 or json.loads(data) != payload:
                raise ValueError()
            required = ["enabled"] if show_on_screen else ["enabled", "visible"]
            if action in {"click", "long_click"}:
                required.append(required_flag)
            if (fields.get("action_attempted") != "true" or fields.get("accepted") not in {"true", "false"}
                    or fields.get("action_id") != str(action_id)
                    or any(fields.get("target_" + key) != "true" for key in required)
                    or any(fields.get("target_" + key) not in {"true", "false"}
                           for key in ("clickable", "long_clickable", "checkable", "checked", "scrollable"))):
                raise ValueError()
            if expected_checked is not None and not show_on_screen and fields.get("guard_checked") != str(expected_checked).lower():
                raise ValueError()
            if show_on_screen and (fields.get("show_scope_validated") != "true"
                    or fields.get("show_cache_clear_count") != "2"
                    or fields.get("show_scroll_steps") != str(len(path)-1)
                    or fields.get("show_root_bounds") != show_root["bounds"] or fields.get("display_id") != "0"
                    or fields.get("target_checkable") != "true"
                    or fields.get("target_checked") != str(expected_checked).lower()
                    or fields.get("target_visible") != str(anchor.visible).lower()
                    or 16908342 not in tuple(int(item) for item in fields.get("target_actions", "").split(",") if item)):
                raise ValueError()
            if fields.get("target_role") != target_role:
                raise ValueError()
            if action == "set_text" and (fields.get("target_editable") != "true"
                    or fields.get("target_password") != "false"
                    or fields.get("set_text_cache_clear_count") != "2"
                    or fields.get("requested_text_base64") != base64.b64encode(replacement_text.encode("ascii")).decode()
                    or 2097152 not in tuple(int(item) for item in fields.get("target_actions", "").split(",") if item)):
                raise ValueError()
            if contextual_click and (fields.get("context_validated") != "true"
                    or fields.get("context_mode") != context_mode
                    or int(fields["context_count"]) != len(context_records)
                    or fields.get("context_root_bounds") != context_root["bounds"]
                    or fields.get("display_id") != "0"):
                raise ValueError()
            if checked_context and (fields.get("checked_context_blank_count") != "1"
                    or fields.get("checked_context_cache_clear_count") != "2"):
                raise ValueError()
            if row_checked and (fields.get("row_scope_validated") != "true"
                    or fields.get("row_cache_clear_count") != "2"
                    or int(fields.get("row_checkable_count", "-1")) != len(row_records)
                    or fields.get("display_id") != "0"):
                raise ValueError()
            if checkable_target and (fields.get("target_checkable") != "true"
                    or fields.get("target_checked") != str(expected_checked).lower()):
                raise ValueError()
            if action == "validated_touch":
                touch_times = {key: int(fields[key]) for key in ("down_start_ns", "down_end_ns", "up_start_ns", "up_end_ns")}
                down_uptime, up_uptime = int(fields["down_uptime_ms"]), int(fields["up_uptime_ms"])
                if (not 0 < down_uptime <= up_uptime
                        or fields.get("context_validated") != "true"
                        or int(fields["context_count"]) != len(context_records)
                        or int(fields["choice_count"]) != len([item for item in context_records if item["checkable"]])
                        or fields.get("down_attempts") != "1" or fields.get("up_attempts") != "1"
                        or fields.get("display_id") != "0" or fields.get("target_checkable") != "true"
                        or fields.get("target_checked") != str(expected_checked).lower()
                        or fields.get("down_accepted") not in {"true", "false"}
                        or fields.get("up_accepted") not in {"true", "false"}
                        or fields.get("accepted") != str(fields["down_accepted"] == "true" and fields["up_accepted"] == "true").lower()
                        or not times["action_start_ns"] <= touch_times["down_start_ns"] <= touch_times["down_end_ns"]
                        <= touch_times["up_start_ns"] <= touch_times["up_end_ns"] <= times["action_end_ns"]):
                    raise ValueError()
                x, y = int(fields["touch_x"]), int(fields["touch_y"])
                if not node.bounds[0] <= x < node.bounds[2] or not node.bounds[1] <= y < node.bounds[3]:
                    raise ValueError()
            if action == "validated_area_double_tap":
                names = ("tap1_down", "tap1_up", "tap2_down", "tap2_up")
                event_times = [(int(fields[name + "_start_ns"]), int(fields[name + "_end_ns"]),
                                int(fields[name + "_uptime_ms"])) for name in names]
                previous_end = times["action_start_ns"]
                previous_uptime = 0
                for name, (event_start, event_end, event_uptime) in zip(names, event_times):
                    if (fields.get(name + "_attempts") != "1"
                            or fields.get(name + "_accepted") not in {"true", "false"}
                            or not previous_end <= event_start <= event_end <= times["action_end_ns"]
                            or not 0 < event_uptime or event_uptime < previous_uptime):
                        raise ValueError()
                    previous_end, previous_uptime = event_end, event_uptime
                gap = event_times[2][2] - event_times[1][2]
                if (fields.get("context_validated") != "true" or int(fields["context_count"]) != len(context_records)
                        or fields.get("tap_count_requested") != "2" or fields.get("display_id") != "0"
                        or fields.get("area_root_bounds") != area_root["bounds"]
                        or fields.get("target_clickable") != "false" or fields.get("target_long_clickable") != "false"
                        or fields.get("tap1_down_accepted") != "true" or fields.get("tap1_up_accepted") != "true"
                        or not 60 <= gap <= 120 or not 60 <= int(fields["inter_tap_gap_ms"]) <= gap
                        or event_times[2][2] - event_times[0][2] > 160
                        or int(fields["double_tap_timeout_ms"]) < 200
                        or fields.get("accepted") != str(all(fields[name + "_accepted"] == "true" for name in names)).lower()
                        or (int(fields["touch_x"]), int(fields["touch_y"])) != node.center):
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
        receipt.update({"anchor_" + key.replace("-", "_"): value
                        for key, value in self._control_description(anchor).items()})
        receipt["target_steps"] = target_steps
        if action == "validated_area_double_tap":
            # The existing device-reported double-tap timeout is a conservative
            # outer envelope for each DOWN/UP pair in this bench gesture.
            # A slow injection may already have activated another UI control.
            envelope = int(fields["double_tap_timeout_ms"])
            if any(event_times[i + 1][2] - event_times[i][2] >= envelope for i in (0, 2)):
                raise failure("dispatched_double_tap_dwell_exceeded", receipt)
        if row_checked:
            receipt.update(row_scope_validated=True, row_checkable_count=len(row_records), row_cache_clear_count=2, display_id=0)
        for key, item in (("guard_steps", guard_steps), ("expected_checked", expected_checked),
                          ("requested_value", payload["value"])):
            if item is not None:
                receipt[key] = item
        result = ActionResult(start, end, snapshot, node, anchor, pre_input_retries,
                              input_method, MappingProxyType(receipt), raw_control_response=output)
        if show_on_screen:
            after = None
            try:
                if receipt["accepted"] is not True:
                    raise AndroidError("show on screen was refused")
                after = self.snapshot(deadline_ns=deadline)
                visible = after.select_unique(replace(selector, visible=True))
                after_scroller = after.select_unique(show_scroll_ancestor)
                after_roots = [item for item in after.nodes if item.parent_index is None]
                if (after.host_start_ns < end or after.boot_id != snapshot.boot_id
                        or after.observer_apk_sha256 != digest or after.foreground_activity != snapshot.foreground_activity
                        or not visible.enabled or visible.bounds[0] < 0 or visible.bounds[1] < 0
                        or visible.bounds[2] <= visible.bounds[0] or visible.bounds[3] <= visible.bounds[1]
                        or not after_scroller.visible or not after_scroller.enabled or not after_scroller.scrollable
                        or len(after_roots) != 1 or not valid_node(after_roots[0])
                        or self._control_description(after_roots[0]) != show_root
                        or not (after_scroller.bounds[0] <= visible.bounds[0] < visible.bounds[2] <= after_scroller.bounds[2]
                                and after_scroller.bounds[1] <= visible.bounds[1] < visible.bounds[3] <= after_scroller.bounds[3])
                        or self._checked_inventory(after, anchor.package) != checked_before):
                    raise AndroidError("show on screen lacks visible unchanged-state readback")
                self._show_path(after, visible, after_scroller)
                if self._clock_ns() >= deadline or after.host_end_ns >= deadline:
                    raise AndroidError("show on screen readback exceeded the original SDK deadline")
            except AndroidError as exc:
                error = failure("show_readback_unverified", receipt)
                error.after_snapshot = after
                error.raw_show_after_xml = getattr(exc, "raw_xml", None)
                error.raw_show_after_observer_response = getattr(exc, "raw_observer_response", None)
                error.show_after_observation_receipt = dict(getattr(exc, "observation_receipt", {}))
                raise error from exc
            receipt.update(show_readback_verified=True, show_checked_count=len(checked_before),
                show_after_xml_sha256=hashlib.sha256(after.raw_xml.encode()).hexdigest(),
                show_after_host_bounds_ns=[after.host_start_ns, after.host_end_ns])
            result = replace(result, control_receipt=MappingProxyType(receipt), after_snapshot=after)
        return result

    @staticmethod
    def _popup_selection(selector: Selector, context: tuple[Selector, ...]) -> dict:
        if (not isinstance(selector, Selector) or not selector.package
                or selector.resource_id != selector.package + ":id/rl"
                or not isinstance(context, tuple) or not 4 <= len(context) <= 12
                or any(not isinstance(item, Selector) or item.package != selector.package
                       or item.visible is not True or not item.text or not item.resource_id for item in context)):
            raise ValueError("popup control requires its exact package/id and positive focused-app context")
        _package(selector.package)
        ids = [item.resource_id for item in context]
        required = {selector.package + ":id/" + name for name in
                    ("tvJBV1info", "tvV1C", "tvPriorityFrequency", "tvPriorityBand")}
        if len(set(ids)) != len(ids) or not required <= set(ids):
            raise ValueError("popup context requires distinct actual info, generation, frequency and band fields")
        return {"selector": {key: value for key, value in vars(selector).items() if value is not None},
                "context": [{key: value for key, value in vars(item).items() if value is not None} for item in context]}

    @staticmethod
    def _popup_fields(output: str) -> dict:
        fields = {}
        for line in output.splitlines():
            if line.startswith("INSTRUMENTATION_RESULT: ") and "=" in line:
                key, value = line[len("INSTRUMENTATION_RESULT: "):].split("=",1)
                if key in fields:
                    raise AndroidError("popup helper returned duplicate fields")
                fields[key] = value
        return fields

    @staticmethod
    def _popup_decode(value: str, *, json_value=False):
        raw = base64.b64decode(value,validate=True)
        if not raw or len(raw) > 196608:
            raise ValueError("popup evidence size")
        text = raw.decode("utf8",errors="strict")
        return json.loads(text) if json_value else text

    @staticmethod
    def _validate_popup(binding, inventory, main_nodes, popup_nodes, selector, selection):
        if not isinstance(binding,dict) or set(binding) != {"anchor_window","popup_window","anchor_context","popup_nodes"}:
            raise ValueError("popup binding")
        main, popup = binding["anchor_window"], binding["popup_window"]
        for window in (main,popup):
            if (not isinstance(window,dict) or any(type(window.get(key)) is not int for key in ("id","type","display_id","layer"))
                    or window["id"] < 0 or window["type"] != 1 or window["display_id"] != 0
                    or any(type(window.get(key)) is not bool for key in ("active","focused"))
                    or window.get("root_package") != selector.package):
                raise ValueError("popup window metadata")
        if not isinstance(inventory,list) or any(not isinstance(item,dict) for item in inventory):
            raise ValueError("popup inventory structure")
        if (not main["active"] or not main["focused"] or popup["active"] or popup["focused"]
                or main["id"] == popup["id"] or popup["layer"] <= main["layer"]
                or not isinstance(inventory,list) or not 2 <= len(inventory) <= 64
                or any(not isinstance(item,dict) for item in inventory)
                or sum(item == main for item in inventory) != 1 or sum(item == popup for item in inventory) != 1
                or sum(item.get("focused") is True for item in inventory) != 1
                or len({item.get("id") for item in inventory}) != len(inventory)):
            raise ValueError("popup/focused window identity")
        if (len(popup_nodes) != 3 or [node.parent_index for node in popup_nodes] != [None,0,1]
                or [node.class_name for node in popup_nodes] != ["android.widget.FrameLayout","android.widget.RelativeLayout","android.widget.ImageView"]
                or popup_nodes[0].resource_id or popup_nodes[2].resource_id or not selector.matches(popup_nodes[1])
                or [dict(node.attributes) for node in popup_nodes] != binding["popup_nodes"]):
            raise ValueError("popup shape")
        for node in popup_nodes:
            if (node.package != selector.package or not node.enabled or not node.visible or node.clickable
                    or node.long_clickable or node.checkable or node.attributes.get("password") != "false"
                    or node.attributes.get("bounds") != popup["bounds"]
                    or node.attributes.get("window-id") != str(popup["id"])
                    or node.bounds[0] < 0 or node.bounds[1] < 0
                    or node.bounds[2] <= node.bounds[0] or node.bounds[3] <= node.bounds[1]):
                raise ValueError("popup node eligibility")
        if any(node.attributes.get("window-id") != str(main["id"]) for node in main_nodes):
            raise ValueError("focused hierarchy window mismatch")
        actual_context = binding["anchor_context"]
        if not isinstance(actual_context,list) or len(actual_context) != len(selection["context"]):
            raise ValueError("focused popup context")
        for actual, wanted in zip(actual_context,selection["context"]):
            matches = [node for node in main_nodes if Selector(**wanted).matches(node)]
            if (len(matches) != 1 or actual.get("selector") != wanted
                    or dict(matches[0].attributes) != actual.get("attributes")
                    or not matches[0].enabled or not matches[0].visible or matches[0].package != selector.package):
                raise ValueError("focused popup context changed")

    @staticmethod
    def _popup_bindings_equal(left, right) -> bool:
        """Compare logical roles across sessions, retaining all local ID guards."""
        def role_binding(value):
            copy = json.loads(json.dumps(value,allow_nan=False))
            if not isinstance(copy,dict) or set(copy) != {"anchor_window","popup_window","anchor_context","popup_nodes"}:
                raise ValueError()
            anchor,popup = copy["anchor_window"],copy["popup_window"]
            aid,pid = anchor["id"],popup["id"]
            if type(aid) is not int or type(pid) is not int or not 0 <= aid <= 2147483647 or not 0 <= pid <= 2147483647 or aid == pid:
                raise ValueError()
            context,nodes = copy["anchor_context"],copy["popup_nodes"]
            if not 4 <= len(context) <= 12 or len(nodes) != 3:
                raise ValueError()
            for record in context:
                attrs = record["attributes"]
                if attrs.pop("window-id") != str(aid):
                    raise ValueError()
            for attrs in nodes:
                if attrs.pop("window-id") != str(pid):
                    raise ValueError()
            del anchor["id"],popup["id"]
            return json.dumps(copy,sort_keys=True,separators=(",",":"),allow_nan=False)
        try:
            return role_binding(left) == role_binding(right)
        except (ValueError,TypeError,KeyError):
            return False

    def popup_snapshot(self, selector: Selector, *, context: tuple[Selector, ...],
                       deadline_ns: int | None = None) -> PopupSnapshot:
        """Read a separate nonfocused popup and its actual focused app anchor."""
        self._no_stream()
        selection = self._popup_selection(selector,context)
        if self.observation_backend != "observer":
            raise AndroidError("popup observation requires the explicit observer backend")
        start = self._clock_ns()
        deadline = min(start+int(self.timeout_s*1e9),deadline_ns) if deadline_ns is not None else start+int(self.timeout_s*1e9)
        boot,digest = self._boot_id(deadline),self._observer_identity(deadline)
        foreground = self._foreground(deadline)
        if foreground != selector.package + "/.V1Screen":
            raise AndroidError("popup observation requires the actual focused V1Screen activity")
        uptime_before = self._uptime(deadline)
        request = uuid.uuid4().hex
        encoded = base64.b64encode(json.dumps(selection,ensure_ascii=True).encode()).decode()
        remaining = (deadline-self._clock_ns())//1_000_000
        if remaining < 1100 or len(encoded) > 65536:
            raise AndroidError("popup observation exceeds its deadline or argument bound")
        try:
            output = self._text(["shell","am","instrument","-w","-r","-e","request",request,
                "-e","timeout_ms",str(min(5000,remaining-1000)),"-e","selection_base64",encoded,POPUP_OBSERVER_COMPONENT],deadline)
        except AndroidError:
            self.force_stop(OBSERVER_PACKAGE)
            raise
        main_xml = popup_xml = None
        receipt = {"request":request,"observer_apk_sha256":digest,"host_start_ns":start,"ui_admitted":False}
        try:
            fields = self._popup_fields(output)
            if (fields.get("request") != request or fields.get("popup_observer_protocol") != "1"
                    or fields.get("popup_version") != OBSERVER_VERSION or fields.get("input_sent") != "false"
                    or fields.get("popup_error") or not re.search(r"^INSTRUMENTATION_CODE:\s*-1\s*$",output,re.MULTILINE)):
                raise ValueError("popup observer identity or result")
            times = {key:int(fields[key]) for key in ("device_start_ns","read_start_ns","read_end_ns","device_end_ns")}
            if not 0 < times["device_start_ns"] <= times["read_start_ns"] <= times["read_end_ns"] <= times["device_end_ns"]:
                raise ValueError("popup observer times")
            receipt.update(times,attempts=int(fields["attempts"]))
            main_xml,popup_xml = (self._popup_decode(fields[key]) for key in ("anchor_xml_base64","popup_xml_base64"))
            if len(main_xml.encode())+len(popup_xml.encode()) > 196608:
                raise ValueError("popup hierarchy total bound")
            main_nodes,popup_nodes = parse_ui(main_xml),parse_ui(popup_xml)
            binding = self._popup_decode(fields["popup_binding_base64"],json_value=True)
            inventory = self._popup_decode(fields["popup_inventory_base64"],json_value=True)
            self._validate_popup(binding,inventory,main_nodes,popup_nodes,selector,selection)
            uptime_after = self._uptime(deadline)
            if (self._boot_id(deadline) != boot or self._foreground(deadline) != foreground
                    or self._observer_identity(deadline) != digest or uptime_after < uptime_before
                    or not uptime_before-0.02 <= times["device_start_ns"]/1e9 <= times["device_end_ns"]/1e9 <= uptime_after+0.02):
                raise ValueError("popup identity or clock changed")
        except (AndroidError,ValueError,TypeError,KeyError,binascii.Error) as exc:
            error = AndroidObservationError("invalid_popup_observation",raw_xml=main_xml,
                raw_observer_response=output,receipt={**receipt,"host_end_ns":self._clock_ns()})
            error.raw_popup_xml,error.raw_popup_observer_response = popup_xml,output
            raise error from exc
        anchor = UiSnapshot(main_nodes,main_xml,start,self._clock_ns(),uptime_before,uptime_after,foreground,boot,
            times["device_start_ns"],times["device_end_ns"],"observer",digest,"popup-1",OBSERVER_VERSION)
        return PopupSnapshot(anchor,popup_nodes,popup_xml,MappingProxyType(binding),tuple(inventory),request,output)

    def validated_window_touch(self, selector: Selector, *, context: tuple[Selector, ...]) -> ActionResult:
        """One explicit native touch of the independently observed nonfocused popup."""
        deadline = self._clock_ns()+int(self.timeout_s*1e9)
        observed = self.popup_snapshot(selector,context=context,deadline_ns=deadline)
        snapshot,node = observed.anchor,observed.popup_nodes[1]
        selection = self._popup_selection(selector,context)
        digest = self._observer_identity(deadline)
        if (digest != snapshot.observer_apk_sha256 or self._boot_id(deadline) != snapshot.boot_id
                or self._foreground(deadline) != snapshot.foreground_activity):
            raise AndroidError("popup session changed before input")
        uptime_before = self._uptime(deadline)
        encode = lambda value:base64.b64encode(json.dumps(value,ensure_ascii=True).encode()).decode()
        binding_encoded,selection_encoded = encode(dict(observed.metadata)),encode(selection)
        request = uuid.uuid4().hex
        start = self._clock_ns()
        remaining = (deadline-start)//1_000_000
        if remaining < 1100 or max(len(binding_encoded),len(selection_encoded)) > 65536:
            raise AndroidError("popup input exceeds its deadline or argument bound")
        base = {"request":request,"input_method":"validated_window_touch","control_action":"validated_window_touch",
            "target_role":"popup","observer_apk_sha256":digest,"response_admitted":False,
            "request_popup_base64":binding_encoded,"request_selection_base64":selection_encoded,
            "popup_observation_request":observed.request}
        output = None
        end = None
        def failure(code,receipt=None):
            return AndroidControlError(code,dict(base,**(receipt or {})),host_start_ns=start,
                host_end_ns=end if end is not None else self._clock_ns(),snapshot=snapshot,node=node,
                raw_control_response=output,raw_popup_xml=observed.popup_raw_xml,
                raw_popup_observer_response=observed.raw_observer_response)
        try:
            output = self._text(["shell","am","instrument","-w","-r","-e","request",request,
                "-e","timeout_ms",str(min(5000,remaining-1000)),"-e","popup_control_protocol","1",
                "-e","selection_base64",selection_encoded,"-e","expected_popup_base64",binding_encoded,POPUP_CONTROL_COMPONENT],deadline,strip=False)
        except AndroidError as exc:
            end = self._clock_ns()
            try:self.force_stop(OBSERVER_PACKAGE)
            except AndroidError:base["cleanup_failed"] = True
            raise failure("uncertain_popup_dispatch") from exc
        end = self._clock_ns()
        try:
            fields = self._popup_fields(output)
            if (fields.get("request") != request or fields.get("popup_control_protocol") != "1"
                    or fields.get("popup_version") != OBSERVER_VERSION
                    or fields.get("control_action") != "validated_window_touch" or fields.get("target_role") != "popup"):
                raise ValueError("popup controller identity")
            if fields.get("control_error"):
                if not re.search(r"^INSTRUMENTATION_CODE:\s*0\s*$",output,re.MULTILINE):
                    raise ValueError("popup error completion")
                raise failure("popup_rejected_or_uncertain",{**fields,"response_admitted":True})
            if not re.search(r"^INSTRUMENTATION_CODE:\s*-1\s*$",output,re.MULTILINE):
                raise ValueError("popup input completion")
            times = {key:int(fields[key]) for key in ("device_start_ns","before_ns","action_start_ns","down_start_ns",
                "down_end_ns","up_start_ns","up_end_ns","action_end_ns","device_end_ns")}
            ordered = list(times.values())
            fresh_binding = self._popup_decode(fields["popup_binding_base64"],json_value=True)
            if (fields.get("window_identity_scope") != "per_instrumentation_role_consistent"
                    or fields.get("source_anchor_window_id") != str(observed.metadata["anchor_window"]["id"])
                    or fields.get("source_popup_window_id") != str(observed.metadata["popup_window"]["id"])
                    or fields.get("action_anchor_window_id") != str(fresh_binding["anchor_window"]["id"])
                    or fields.get("action_popup_window_id") != str(fresh_binding["popup_window"]["id"])):
                raise ValueError("popup role identity receipt")
            if (ordered[0] <= 0 or ordered != sorted(ordered) or fields.get("action_attempted") != "true"
                    or fields.get("display_id") != "0" or fields.get("down_attempts") != "1" or fields.get("up_attempts") != "1"
                    or any(fields.get(key) not in {"true","false"} for key in ("accepted","down_accepted","up_accepted"))
                    or fields["accepted"] != str(fields["down_accepted"] == "true" and fields["up_accepted"] == "true").lower()
                    or not 0 < int(fields["down_uptime_ms"]) <= int(fields["up_uptime_ms"])
                    or (int(fields["touch_x"]),int(fields["touch_y"])) != node.center
                    or not self._popup_bindings_equal(fresh_binding,dict(observed.metadata))):
                raise ValueError("popup input receipt")
            uptime_after = self._uptime(deadline)
            if (self._boot_id(deadline) != snapshot.boot_id or self._observer_identity(deadline) != digest
                    or uptime_after < uptime_before or not uptime_before-0.02 <= ordered[0]/1e9 <= ordered[-1]/1e9 <= uptime_after+0.02):
                raise ValueError("popup action identity or clocks")
        except AndroidControlError:raise
        except (AndroidError,ValueError,KeyError,TypeError,binascii.Error) as exc:
            raise failure("invalid_popup_control_receipt") from exc
        receipt = dict(base,**fields)
        receipt.update(times,response_admitted=True,accepted=fields["accepted"] == "true",action_attempted=True,boot_id=snapshot.boot_id)
        receipt.update({"target_"+key.replace("-","_"):val for key,val in self._control_description(node).items()})
        return ActionResult(start,end,snapshot,node,node,(),"validated_window_touch",MappingProxyType(receipt),
                            observed.popup_raw_xml,observed.raw_observer_response,raw_control_response=output)

    def screenshot(self, path: str | Path, *, deadline_ns: int | None = None) -> dict[str, int | str]:
        start = self._clock_ns()
        data = self._run(["exec-out", "screencap", "-p"], deadline_ns=deadline_ns)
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
