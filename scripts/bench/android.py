"""Bounded ADB control and fresh UI observations for an explicitly selected device.

The caller owns policy, evidence storage and restoration. Host request/completion
bounds and Android uptime are observations, not a synchronized rendering clock.
"""

from __future__ import annotations

import math
import base64
import binascii
import json
import os
import re
import subprocess
import time
import uuid
import xml.etree.ElementTree as ET
from dataclasses import dataclass, replace
from pathlib import Path
from types import MappingProxyType
from typing import Callable, Mapping

OBSERVER_PACKAGE = "org.v1simple.observer"
OBSERVER_VERSION = "1.1"
OBSERVER_VERSION_CODE = "2"
OBSERVER_COMPONENT = OBSERVER_PACKAGE + "/.Observer"
CONTROL_COMPONENT = OBSERVER_PACKAGE + "/.Control"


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


class AndroidDevice:
    def __init__(self, serial: str, *, adb: str = "adb", timeout_s: float = 15,
                 runner: Callable = subprocess.run, clock_ns: Callable = time.monotonic_ns,
                 observation_backend: str = "uiautomator", observer_apk_sha256: str | None = None):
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
        self._run(["shell", "input", "keyevent", "224"])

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
