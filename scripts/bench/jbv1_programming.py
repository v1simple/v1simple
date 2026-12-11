"""Preserving detector programming through the real JBV1 app and BLE proxy.

Detector bytes belong to the existing live replay owner. The main-screen
summary is independent app evidence; popup text alone does not report a bit.
"""
from __future__ import annotations

from copy import deepcopy
from dataclasses import replace
import hashlib
import json
from pathlib import Path
import time
from types import SimpleNamespace

from android import AndroidDevice, AndroidObservationDeadline, parse_ui
from behavior_state import BehaviorFailure, Incomplete, atomic_json
from jbv1 import (SELECTED_APP_BUILD, Jbv1Driver, PACKAGE, RECOVERY_FILE as APP_RECOVERY_FILE, SUPPORTED_VERSION,
                  _bounds, _disconnected_main, _identity, _prepare_awake, _pump, _require_pass,
                  _same, _selector, _wait_app, read_v1_fields)
from jbv1_controls import _command_valid
from jbv1_programming_contract import (MUTATIONS, find_user_bytes_baseline,
                                       grade_user_bytes_programming, user_bytes_target)


RECOVERY_FILE = "jbv1-programming-recovery.json"
SNAPSHOT_CHECK = "jbv1_programming_snapshot"
CHECK = "jbv1_programming_write"
RESTORATION_CHECK = "jbv1_programming_restoration"
LIFECYCLE_CHECK = "jbv1_programming_lifecycle"
CHECKS = (SNAPSHOT_CHECK, CHECK, RESTORATION_CHECK, LIFECYCLE_CHECK, "jbv1_android_restoration")
OWNED_BIT = (0, 0)
QUICK_CONTROLS = (("tvX", "X"), ("tvK", "K"), ("tvLaser", "LASER"), ("tvClose", "CLOSE"))
PROGRAMMING_CASES = (
    {"case_id": "x", "owned_bit": (0, 0), "field": "x_enabled", "summary_resource": "tvXEnabled",
     "summary_text": "x_programming_text", "resource": "tvX", "text": "X"},
    {"case_id": "k", "owned_bit": (0, 1), "field": "k_enabled", "summary_resource": "tvKEnabled",
     "summary_text": "k_programming_text", "resource": "tvK", "text": "K"},
    {"case_id": "laser", "owned_bit": (0, 3), "field": "laser_enabled", "summary_resource": "tvLaserEnabled",
     "summary_text": "laser_programming_text", "resource": "tvLaser", "text": "LASER"},
)
CASE_IDS = tuple(case["case_id"] for case in PROGRAMMING_CASES)
QUICK_CHANGE_BANDS = ("x", "k")
MAIN_CONTEXT_FIELDS = ("screen", "connected", "device_generation", "app_info", "programming_profile_label", "mode")
SCOPE = "X, K and front Laser programming bits, each restored before the next; six-byte readback and reopened app UI; no physical detector or full app-database backup"

def programming_scope(case_ids):
    if case_ids == QUICK_CHANGE_BANDS:
        return "X and K Quick Change with six-byte detector readback, reopened app UI and original state after each band"
    if case_ids == CASE_IDS:
        return SCOPE
    raise ValueError("Unknown Quick Change case selection")



def _case(case_id):
    matches = [case for case in PROGRAMMING_CASES if case["case_id"] == case_id]
    if len(matches) != 1:
        raise Incomplete("programming case is outside the selected direct-control scope")
    return matches[0]


def _main_context(fields):
    if (fields.get("screen") != "v1" or fields.get("connected") is not True
            or fields.get("device_generation") != "GN2" or fields.get("programming_profile_label") != "Unknown"
            or not isinstance(fields.get("app_info"), str) or not fields["app_info"]
            or fields.get("mode") not in {"A", "l", "L"}):
        return None
    return {key: fields[key] for key in MAIN_CONTEXT_FIELDS}


def _quick_selector(resource="tvX", text="X"):
    return _selector(resource, text=text, class_name="android.widget.TextView", enabled=True, clickable=True)


def _selector_dict(selector):
    return {key: value for key, value in vars(selector).items() if value is not None}


def _quick_area_bounds(nodes, selector):
    if any(node.package == PACKAGE and node.visible and node.text.splitlines()[:1] == ["V1 ONLINE"]
           for node in nodes):
        return None
    targets = [node.bounds for node in nodes if selector.matches(node)]
    return targets[0] if len(targets) == 1 else None


def read_programming_fields(snapshot):
    """Read actual band summaries; front Laser state requires independent pixels."""
    nodes = parse_ui(snapshot.raw_xml)
    actual = SimpleNamespace(**{**vars(snapshot), "nodes": nodes})
    fields = read_v1_fields(actual)
    fields.update(programming_profile_label=None)
    for case in PROGRAMMING_CASES:
        fields.update({case["field"]: None, case["summary_text"]: None})
    fields["quick_change_visible"] = all(
        len([node for node in nodes if _quick_selector(resource, text).matches(node) and 16 in node.action_ids]) == 1
        for resource, text in QUICK_CONTROLS)
    if (snapshot.foreground_activity != PACKAGE + "/.V1Screen"
            or fields.get("connected") is not True or fields.get("screen") != "v1"):
        return fields
    profiles = [node for node in nodes if node.package == PACKAGE and node.visible
                and node.resource_id == PACKAGE + ":id/tvProfileSweeps"]
    if len(profiles) == 1:
        fields["programming_profile_label"] = profiles[0].text
    for case in PROGRAMMING_CASES:
        matches = [node for node in nodes if node.package == PACKAGE and node.visible
                   and node.resource_id == PACKAGE + ":id/" + case["summary_resource"]]
        if len(matches) != 1:
            continue
        text = matches[0].text
        fields[case["summary_text"]] = text
        if case["case_id"] == "x":
            if text in ("XF", "XO", "XR"):
                fields[case["field"]] = True
            elif text == "X":
                fields[case["field"]] = False
        elif case["case_id"] == "k":
            if text in ("KF", "KO", "KR", "KF+V", "KO+V", "KR+V"):
                fields[case["field"]] = True
            elif text == "K":
                fields[case["field"]] = False
    visual = getattr(snapshot, "programming_visual", None)
    if visual is not None and visual.get("qualified") is True and type(visual.get("laser_enabled")) is bool:
        fields["laser_enabled"] = visual.get("laser_enabled")
    return fields


def _laser_context(snapshot):
    from jbv1_programming_visual import SUPPORTED_LASER_TEXTS

    fields = read_programming_fields(snapshot)
    if (fields.get("screen") != "v1" or fields.get("connected") is not True
            or fields.get("programming_profile_label") != "Unknown"
            or type(fields.get("x_enabled")) is not bool or type(fields.get("k_enabled")) is not bool
            or fields.get("laser_programming_text") not in SUPPORTED_LASER_TEXTS):
        return None
    resources = ("tvJBV1info", "tvV1C", "tvProfileSweeps", "tvXEnabled", "tvKEnabled", "tvLaserEnabled")
    context = {key: getattr(snapshot, key) for key in ("foreground_activity", "boot_id", "observation_backend",
        "observer_apk_sha256", "observer_protocol", "observer_version")}
    context["nodes"] = {}
    for resource in resources:
        matches = [node for node in parse_ui(snapshot.raw_xml) if _selector(resource, enabled=True).matches(node)]
        if len(matches) != 1 or matches[0].attributes.get("password") == "true":
            return None
        node = matches[0]
        if node.bounds[0] < 0 or node.bounds[1] < 0 or node.bounds[2] <= node.bounds[0] or node.bounds[3] <= node.bounds[1]:
            return None
        # A sibling ordinal can change when an unrelated transient view appears.
        # Resource identity, content, state and geometry still have to match.
        attributes = {key:value for key,value in node.attributes.items() if key != "index"}
        context["nodes"][resource] = {"attributes": attributes, "bounds": list(node.bounds), "text": node.text}
    return context


def _png_rgb(path):
    from PIL import Image
    import numpy as np

    with Image.open(path) as source:
        if source.format != "PNG" or source.mode not in ("RGB", "RGBA"):
            raise Incomplete("programming screenshot is not supported native RGB PNG data")
        pixels = np.asarray(source)
        if source.mode == "RGBA" and not bool((pixels[:, :, 3] == 255).all()):
            raise Incomplete("programming screenshot contains unqualified transparency")
        return pixels[:, :, :3].copy()


class ProgrammingDriver(Jbv1Driver):
    """Bracket each Laser screenshot with independent complete UI reads."""
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self._snapshot_only = False
        self._visual_attempts = 0
        self.programming_case = None

    def _record(self, snapshot, label):
        if self._snapshot_only:
            return snapshot
        record = super()._record(snapshot, label)
        evidence = getattr(snapshot, "programming_visual_evidence", None)
        if evidence is not None:
            record["programming_visual"] = deepcopy(evidence)
            atomic_json(self.directory / (record["source_id"] + ".json"), record)
        return record

    def _snapshot(self, label, deadline_ns):
        self._snapshot_only = True
        try:
            return super().observe(label, deadline_ns=deadline_ns)
        finally:
            self._snapshot_only = False

    def observe(self, label, *, deadline_ns=None):
        from jbv1_programming_visual import observe_laser_enabled

        if self.programming_case != "laser":
            return super().observe(label, deadline_ns=deadline_ns)
        before = self._snapshot(label + "_before_image", deadline_ns)
        before_context = _laser_context(before)
        if before_context is None:
            return self._record(before, label)
        reserve = int(self.device.timeout_s * 1e9) + 1_100_000_000
        if deadline_ns is not None and deadline_ns - time.monotonic_ns() <= reserve:
            self._record(before, label + "_image_budget")
            raise AndroidObservationDeadline("insufficient_observer_budget")
        self._visual_attempts += 1
        prefix = f"laser-{self._visual_attempts:05d}"
        receipt = {"schema": 1, "stage": "before_image", "before_context": before_context,
                   "before_snapshot": self._snapshot_metadata(before)}
        receipt["before_xml"] = self._raw(prefix + "-before.xml", before.raw_xml)
        receipt_path = self.directory / (prefix + ".json")
        atomic_json(receipt_path, receipt)
        try:
            image_path = self.directory / (prefix + ".png")
            if image_path.exists():
                raise Incomplete("programming screenshot evidence already exists")
            shot = self.device.screenshot(image_path, deadline_ns=deadline_ns)
            image_path.chmod(0o600)
            receipt["screenshot"] = {"path": image_path.name, "sha256": hashlib.sha256(image_path.read_bytes()).hexdigest(),
                "host_bounds_ns": [shot.get("host_start_ns"), shot.get("host_end_ns")]}
            receipt["stage"] = "image_captured"
            atomic_json(receipt_path, receipt)
            after = self._snapshot(label + "_after_image", deadline_ns)
            receipt["after_xml"] = self._raw(prefix + "-after.xml", after.raw_xml)
            receipt["after_snapshot"] = self._snapshot_metadata(after)
            after_context = _laser_context(after)
            receipt["after_context"] = after_context
            bounds = receipt["screenshot"]["host_bounds_ns"]
            if (not _bounds(bounds) or before.host_end_ns > bounds[0] or bounds[1] > after.host_start_ns
                    or after.host_end_ns <= before.host_start_ns
                    or deadline_ns is not None and after.host_end_ns > deadline_ns):
                raise Incomplete("programming screenshot is outside its original UI/capture deadline bounds")
            identity_keys = ("boot_id", "foreground_activity", "observation_backend", "observer_apk_sha256", "observer_protocol", "observer_version")
            if any(getattr(before, key) != getattr(after, key) for key in identity_keys):
                raise Incomplete("programming screenshot crossed an Android app, boot or helper identity")
            if _same(before_context, after_context):
                target = before_context["nodes"]["tvLaserEnabled"]
                visual = observe_laser_enabled(_png_rgb(image_path), target["bounds"], text=target["text"])
            else:
                visual = {"laser_enabled": None, "qualified": False, "reason": "UI context changed across screenshot"}
            receipt.update(stage="complete", reader=visual, host_bounds_ns=[before.host_start_ns, after.host_end_ns])
            atomic_json(receipt_path, receipt)
            combined = replace(after, host_start_ns=before.host_start_ns,
                device_uptime_before_s=before.device_uptime_before_s,
                device_observation_start_ns=before.device_observation_start_ns,
                observation_retries=before.observation_retries + after.observation_retries)
            wrapped = SimpleNamespace(**vars(combined), programming_visual=visual, programming_visual_evidence=receipt)
            return self._record(wrapped, label)
        except BaseException as exc:
            receipt.update(stage="failed", error=type(exc).__name__)
            atomic_json(receipt_path, receipt)
            raise

    def _raw(self, name, raw):
        value = raw.encode() if isinstance(raw, str) else raw
        with (self.directory / name).open("xb") as stream:
            stream.write(value)
        (self.directory / name).chmod(0o600)
        return {"path": name, "sha256": hashlib.sha256(value).hexdigest()}

    @staticmethod
    def _snapshot_metadata(snapshot):
        return {key: getattr(snapshot, key) for key in ("host_start_ns", "host_end_ns", "foreground_activity", "boot_id",
            "observation_backend", "observer_apk_sha256", "observer_protocol", "observer_version")}

    def revalidate_visual_observations(self):
        from jbv1_programming_visual import observe_laser_enabled

        for row in self.observations:
            if Path(row["ui_xml_path"]).name != row["ui_xml_path"]:
                raise Incomplete("programming observation source path changed")
            source_path = self.directory / row["ui_xml_path"]
            if source_path.is_symlink() or hashlib.sha256(source_path.read_bytes()).hexdigest() != row["ui_xml_sha256"]:
                raise Incomplete("programming original observation XML changed")
            evidence = row.get("programming_visual")
            if evidence is None:
                if row["fields"].get("laser_enabled") is not None:
                    raise Incomplete("programming Laser value lacks its original screenshot evidence")
                self._validate_projection(row, source_path.read_bytes(), None)
                continue
            raw = {}
            for key in ("before_xml", "after_xml", "screenshot"):
                item = evidence[key]
                if not isinstance(item.get("path"), str) or Path(item["path"]).name != item["path"]:
                    raise Incomplete("programming visual source path changed")
                path = self.directory / item["path"]
                if path.is_symlink() or hashlib.sha256(path.read_bytes()).hexdigest() != item["sha256"]:
                    raise Incomplete("programming original screenshot or XML changed")
                raw[key] = path.read_bytes()
            contexts = {}
            for when, key in (("before", "before_xml"), ("after", "after_xml")):
                sample = SimpleNamespace(**evidence[when + "_snapshot"], raw_xml=raw[key], nodes=parse_ui(raw[key]))
                contexts[when] = _laser_context(sample)
                if not _same(contexts[when], evidence[when + "_context"]):
                    raise Incomplete("programming screenshot context differs from original XML")
            before, after = evidence["before_snapshot"], evidence["after_snapshot"]
            shot = evidence["screenshot"]["host_bounds_ns"]
            identities = ("foreground_activity", "boot_id", "observation_backend", "observer_apk_sha256", "observer_protocol", "observer_version")
            if (not _bounds(shot) or before["host_end_ns"] > shot[0] or shot[1] > after["host_start_ns"]
                    or any(before[key] != after[key] or row.get(key) != after[key] for key in identities)
                    or row["host_bounds_ns"] != [before["host_start_ns"], after["host_end_ns"]]
                    or row["ui_xml_sha256"] != evidence["after_xml"]["sha256"]
                    or source_path.read_bytes() != raw["after_xml"]):
                raise Incomplete("programming visual observation no longer covers its full source bracket")
            if _same(contexts["before"], contexts["after"]):
                target = contexts["before"]["nodes"]["tvLaserEnabled"]
                visual = observe_laser_enabled(_png_rgb(self.directory / evidence["screenshot"]["path"]), target["bounds"], text=target["text"])
            else:
                visual = {"laser_enabled": None, "qualified": False, "reason": "UI context changed across screenshot"}
            if not _same(visual, evidence["reader"]) or not _same(visual.get("laser_enabled"), row["fields"].get("laser_enabled")):
                raise Incomplete("programming Laser projection differs from original pixels")
            self._validate_projection(row, raw["after_xml"], visual)

    @staticmethod
    def _validate_projection(row, raw, visual):
        sample = SimpleNamespace(raw_xml=raw, nodes=parse_ui(raw), foreground_activity=row["foreground_activity"],
                                 programming_visual=visual)
        fields = read_programming_fields(sample)
        keys = ("screen", "connected", "device_generation", "app_info", "programming_profile_label", "quick_change_visible",
                *(key for case in PROGRAMMING_CASES for key in (case["field"], case["summary_text"])))
        if any(not _same(fields.get(key), row["fields"].get(key)) for key in keys):
            raise Incomplete("programming app projection differs from original XML and pixels")


def _latest_model(events):
    commands = [row for row in events if row.get("state") == "detector_command"]
    if not commands:
        raise Incomplete("programming has no actual detector model callback")
    model = commands[-1].get("modelState")
    try:
        user_bytes_target(model, owned_bit=OWNED_BIT, enabled=True)
    except (TypeError, ValueError, KeyError) as exc:
        raise Incomplete("programming has no complete supported detector model") from exc
    return deepcopy(model)


class _Navigation:
    def __init__(self, runner, driver, proof, path):
        self.runner, self.driver, self.device = runner, driver, driver.device
        self.proof, self.path = proof, path

    def save(self):
        self.proof.update(android_observations=deepcopy(self.driver.observations),
                          android_actions=deepcopy(self.driver.actions),
                          android_observation_errors=deepcopy(self.driver.observation_errors))
        atomic_json(self.path, self.proof)

    def wait(self, expected, label, *, start_ns, deadline_ns):
        result = _wait_app(self.runner, self.driver, expected, start_ns=start_ns,
                           deadline_ns=deadline_ns, label=label)
        self.save()
        _require_pass(result)
        return result["witness"]

    def connect(self, label, *, deadline_ns):
        index = len(self.runner.replay.events)
        action = self.driver.semantic_click(label + "_connect", _selector("btConnect", text="Connect", clickable=True))
        self.save()
        self.wait({"connected": True, "screen": "v1"}, label + "_connected",
                  start_ns=action["host_bounds_ns"][1], deadline_ns=deadline_ns)
        return index

    def baseline(self, label, *, after_event_index, deadline_ns, expected_model=None, case_id=None):
        selected = _case(case_id) if case_id is not None else None
        self.driver.programming_case = case_id
        def judge(*, deadline_ns, observed_until_ns=None):
            observed = self.driver.observations[-1]
            fields = observed.get("fields", {})
            try:
                model = _latest_model(self.runner.replay.events)
                if expected_model is not None and not _same(model, expected_model):
                    raise Incomplete("programming readback model does not yet match its owned target")
                wire = find_user_bytes_baseline(self.runner.replay.events, model,
                    before_ns=observed["host_bounds_ns"][0], after_event_index=after_event_index)
                if (_main_context(fields) is None or not model["userBytes"][1] & 1
                        or selected is not None and (type(fields.get(selected["field"])) is not bool
                            or fields[selected["field"]] is not bool(model["userBytes"][selected["owned_bit"][0]]
                                                                    & (1 << selected["owned_bit"][1])))):
                    raise Incomplete("programming lacks fresh general context or its selected case UI evidence")
            except Incomplete as exc:
                return {"result": "INCOMPLETE", "reason": str(exc)}
            return {"result": "PASS", "witness": observed, "model": model, "wire": wire}
        result = _wait_app(self.runner, self.driver, None, start_ns=time.monotonic_ns(),
                           deadline_ns=deadline_ns, label=label, judge=judge)
        self.save()
        _require_pass(result)
        return result

    def reconnect(self, label, *, deadline_ns, expected_model=None, case_id=None):
        if case_id is not None:
            _case(case_id)
        self.driver.programming_case = case_id
        if time.monotonic_ns() >= deadline_ns:
            raise Incomplete("programming cold-read deadline expired before navigation")
        before = self.device.process_state(PACKAGE)
        lifecycle = {"label": label, "host_start_ns": time.monotonic_ns(), "before": before}
        self.proof["app_lifecycle"].append(lifecycle)
        self.save()
        self.device.force_stop(PACKAGE)
        stopped = self.device.process_state(PACKAGE)
        lifecycle["stopped"] = stopped
        self.save()
        if stopped.get("pid") is not None or stopped.get("returncode") != 1:
            raise Incomplete("programming reread did not stop the original app process")
        if time.monotonic_ns() >= deadline_ns:
            raise Incomplete("programming cold-read deadline expired before launch")
        self.device.launch(PACKAGE)
        launched = self.device.process_state(PACKAGE)
        lifecycle.update(launched=launched, host_end_ns=time.monotonic_ns())
        self.save()
        if (launched.get("pid") is None or launched.get("returncode") != 0
                or before.get("pid") is not None and before["pid"] == launched["pid"]
                or any(row.get("boot_id") != self.driver.boot_id for row in (before, stopped, launched))):
            raise Incomplete("programming reread did not establish a fresh same-boot app process")
        self.wait({"screen": "main", "connected": False}, label + "_main",
                  start_ns=lifecycle["host_start_ns"], deadline_ns=deadline_ns)
        index = self.connect(label, deadline_ns=deadline_ns)
        case_arguments = {"case_id": case_id} if case_id is not None else {}
        result = self.baseline(label + "_fresh_bytes", after_event_index=index,
                               deadline_ns=deadline_ns, expected_model=expected_model, **case_arguments)
        lifecycle.update(readback_source_id=result["witness"]["source_id"],
                         query_index=result["wire"]["baseline_event_index"], complete=True)
        self.save()
        return result

    def hold_quick_area(self, label, before, context, deadline_ns):
        area = _selector("llSettings", class_name="android.widget.LinearLayout", enabled=True)
        previous_bounds = None

        def settled(snapshot):
            nonlocal previous_bounds
            if snapshot.boot_id != before["boot_id"] or snapshot.foreground_activity != PACKAGE + "/.V1Screen":
                raise Incomplete("programming screen or Android boot changed before the menu hold")
            # The V1 ONLINE banner can clear as the location row appears and moves llSettings.
            # Re-resolve the area before dispatch. A screen read never repeats a gesture.
            bounds = _quick_area_bounds(snapshot.nodes, area)
            if bounds is not None and bounds == previous_bounds:
                return True
            self.driver._record(snapshot, "programming_menu_layout")
            _pump(self.runner)
            previous_bounds = bounds
            return False

        return self.driver.area_long_press(label, area, context=context,
                                           snapshot_ready=settled, deadline_ns=deadline_ns)

    def open_quick(self, before, *, deadline_ns):
        fields = before["fields"]
        context = tuple(_selector(resource, text=text) for resource, text in (
            ("tvJBV1info", fields["app_info"]), ("tvV1C", "GN2"),
            ("tvXEnabled", fields["x_programming_text"]), ("tvProfileSweeps", "Unknown")))
        action = self.hold_quick_area("open_programming_quick_change", before, context, deadline_ns)
        self.save()
        receipt = action.get("control_receipt") or {}
        if (action.get("input_method") != "adb_area_long_press" or receipt.get("command_completed") is not True
                or receipt.get("transport_outcome") != "command_completed"):
            raise Incomplete("programming popup navigation has no completed once-only area hold")
        return self.wait({"quick_change_visible": True}, "programming_quick_change",
                         start_ns=action["host_bounds_ns"][1], deadline_ns=deadline_ns)


class _Owner:
    def __init__(self, runner, navigation, initial, binding, *, case_ids=CASE_IDS):
        self.runner, self.navigation, self.driver = runner, navigation, navigation.driver
        self.proof = navigation.proof
        self.path = Path(runner.directory) / RECOVERY_FILE
        if self.path.exists():
            raise Incomplete("detector programming ownership already exists")
        self.original = deepcopy(initial["model"])
        self.case_ids = case_ids
        self.data = {"schema": 1, "scope": programming_scope(case_ids), "binding": deepcopy(binding),
                     "original_model": self.original, "baseline": deepcopy(initial),
                     "anchor_index": initial["wire"]["baseline_event_index"],
                     "generation": initial["wire"]["transport_generation"], "intents": [],
                     "selected_cases": list(case_ids), "case_results": [],
                     "restoration": "required", "collection_completed": False}
        self.save()

    def save(self):
        self.data.update(observations=deepcopy(self.driver.observations), actions=deepcopy(self.driver.actions))
        atomic_json(self.path, self.data)
        self.proof["programming"] = deepcopy(self.data)
        self.navigation.save()

    def _owns_write(self, command, event_index, before_model):
        for position, intent in enumerate(self.data["intents"]):
            case = _case(intent.get("case_id"))
            action = intent.get("action", {})
            receipt = action.get("control_receipt") or {}
            following = self.data["intents"][position + 1:]
            end = following[0]["event_start_index"] if following else len(self.runner.replay.events)
            if intent.get("status") == "verified":
                end = min(end, intent["event_end_index"])
            if (intent.get("owned_bit") != list(case["owned_bit"]) or intent.get("ui_field") != case["field"]
                    or intent.get("save_target") != _selector_dict(_quick_selector(case["resource"], case["text"]))
                    or not _same(intent.get("before_model"), before_model)):
                continue
            if (intent["event_start_index"] <= event_index < end
                    and _bounds(action.get("host_bounds_ns")) and action.get("input_method") == "semantic_click"
                    and receipt.get("action_attempted") in (True, "true")
                    and action.get("target", {}).get("resource_id") == PACKAGE + ":id/" + case["resource"]
                    and action.get("value") is intent["enabled"]
                    and command["hostMonotonicNs"] >= max(intent["pending_ns"], action["host_bounds_ns"][0])
                    and _command_valid(command, 0x13, bytes(intent["target_user_bytes"]))):
                return intent
        return None

    def current(self):
        _pump(self.runner)
        events = self.runner.replay.events
        index = self.proof.get("upstream_anchor_index", self.data["anchor_index"])
        anchor = events[index]
        model = deepcopy(self.original)
        sequence, when = anchor["commandSequence"], anchor["hostMonotonicNs"]
        for event_index, row in enumerate(events[index + 1:], index + 1):
            if row.get("state") == "session_transport" and row.get("active") is not True:
                raise Incomplete("programming upstream owner retired during the owned transaction")
            if row.get("state") != "detector_command":
                continue
            if (type(row.get("transportGeneration")) is not int or row["transportGeneration"] != self.data["generation"]
                    or type(row.get("commandSequence")) is not int or row["commandSequence"] != sequence + 1
                    or type(row.get("hostMonotonicNs")) is not int or row["hostMonotonicNs"] < when):
                raise Incomplete("programming callback stream lost its actual order or generation")
            if row.get("commandID") == 0x13 and row.get("accepted") is True:
                intent = self._owns_write(row, event_index, model)
                if intent is None:
                    raise Incomplete("programming recovery refuses an unowned user-byte write")
                model = {**deepcopy(self.original), "userBytes": deepcopy(intent["target_user_bytes"])}
            elif row.get("commandID") in MUTATIONS:
                raise Incomplete("programming recovery refuses another detector mutation")
            if not _same(row.get("modelState"), model):
                raise Incomplete("programming recovery refuses changed nonowned detector state")
            sequence, when = row["commandSequence"], row["hostMonotonicNs"]
        return model

    def grade(self, intent, *, closed_ns=None, event_end_index=None):
        return grade_user_bytes_programming(self.runner.replay.events, intent["before_ui"], intent["action"],
            self.driver.observations, original_model=intent["before_model"], expected_user_bytes=intent["target_user_bytes"],
            owned_bit=tuple(intent["owned_bit"]), baseline_event_index=intent["baseline"]["baseline_event_index"],
            deadline_ns=intent["response_deadline_ns"], save_target=intent["save_target"], save_route="immediate_toggle",
            event_end_index=event_end_index, observed_until_ns=closed_ns)

    def wait_write(self, intent):
        """Let an asynchronous app write arrive before stopping its process."""
        expected = {**deepcopy(intent["before_model"]), "userBytes": intent["target_user_bytes"]}
        deadline = intent["response_deadline_ns"]
        while time.monotonic_ns() < deadline:
            _pump(self.runner)
            writes = [row for row in self.runner.replay.events[intent["event_start_index"]:]
                      if row.get("state") == "detector_command" and row.get("commandID") == 0x13]
            if any(not _command_valid(row, 0x13, bytes(intent["target_user_bytes"])) for row in writes):
                raise BehaviorFailure("programming input produced a rejected or different actual user-byte write")
            current = self.current()
            matches = [row for row in writes if type(row.get("hostMonotonicNs")) is int
                       and intent["action"]["host_bounds_ns"][0] <= row["hostMonotonicNs"] <= deadline]
            if matches and _same(current, expected):
                intent["write_delivery"] = {"result": "PASS", "actual_callbacks": deepcopy(matches),
                                             "observed_ns": time.monotonic_ns(), "deadline_ns": deadline}
                self.save()
                return
            self.runner.wait(.05)
        intent["write_delivery"] = {"result": "INCOMPLETE", "deadline_ns": deadline,
                                     "reason": "no owned actual user-byte write before the original response deadline"}
        self.save()
        raise Incomplete(intent["write_delivery"]["reason"])

    def change(self, baseline, enabled, *, case_id="x", restoring=False):
        case = _case(case_id)
        model, before = baseline["model"], baseline["witness"]
        if (not _same(self.current(), model) or before["fields"].get("programming_profile_label") != "Unknown"
                or before["fields"].get(case["field"]) is not (not enabled)
                or not model["userBytes"][1] & 1
                or not restoring and not _same(model, self.original)):
            raise Incomplete("programming input lacks the fresh original or owned opposite state")
        deadline = time.monotonic_ns() + 45_000_000_000
        self.navigation.open_quick(before, deadline_ns=deadline)
        self.current()
        target = user_bytes_target(model, owned_bit=case["owned_bit"], enabled=enabled)
        if restoring and target != self.original["userBytes"]:
            raise Incomplete("programming compensation may target only the complete original bytes")
        intent = {"id": len(self.data["intents"]) + 1, "restoring": restoring, "enabled": enabled,
                  "case_id": case_id, "owned_bit": list(case["owned_bit"]), "ui_field": case["field"],
                  "before_ui": deepcopy(before), "before_model": deepcopy(model), "baseline": deepcopy(baseline["wire"]),
                  "target_user_bytes": target, "pending_ns": time.monotonic_ns(),
                  "event_start_index": len(self.runner.replay.events), "status": "intent_recorded",
                  "save_target": _selector_dict(_quick_selector(case["resource"], case["text"]))}
        self.data["intents"].append(intent)
        self.data["restoration"] = "required"
        for key in ("restoration_result", "restored", "restoration_event_end_index"):
            self.data.pop(key, None)
        self.save()
        action_count = len(self.driver.actions)
        try:
            action = self.driver.semantic_click(("restore_" if restoring else "change_") + case_id + "_programming",
                                                _quick_selector(case["resource"], case["text"]), value=enabled)
            intent["action"] = deepcopy(action)
            intent["response_deadline_ns"] = action["host_bounds_ns"][1] + 45_000_000_000
            self.save()
            self.wait_write(intent)
            expected = {**deepcopy(model), "userBytes": target}
            reopened = self.navigation.reconnect("programming_" + case_id + ("_restore" if restoring else "_changed"),
                deadline_ns=intent["response_deadline_ns"], expected_model=expected, case_id=case_id)
            intent["reopened"] = deepcopy(reopened)
            _pump(self.runner)
            intent.update(closed_ns=time.monotonic_ns(), event_end_index=len(self.runner.replay.events))
            result = self.grade(intent, closed_ns=intent["closed_ns"], event_end_index=intent["event_end_index"])
            intent.update(result=result, status="verified" if result["result"] == "PASS" else "not_verified")
            self.save()
            _require_pass(result)
            return result
        except BaseException as exc:
            if len(self.driver.actions) > action_count:
                intent.setdefault("action", deepcopy(self.driver.actions[action_count]))
            intent.setdefault("closed_ns", time.monotonic_ns())
            intent.setdefault("event_end_index", len(self.runner.replay.events))
            intent.update(error=type(exc).__name__, status="not_verified")
            self.save()
            raise

    def restore(self):
        if self.data["restoration"] == "verified":
            try:
                if not _same(self.current(), self.original):
                    raise Incomplete("programming state changed after its verified restoration")
            except BaseException:
                self.data["restoration"] = "unverified"
                self.save()
                raise
            return self.data["restoration_result"]
        try:
            model = self.current()
            fresh = self.navigation.reconnect("programming_cleanup_read", deadline_ns=time.monotonic_ns() + 60_000_000_000,
                                              expected_model=model)
            original_context = _main_context(self.data["baseline"]["witness"]["fields"])
            if original_context is None or not _same(_main_context(fresh["witness"]["fields"]), original_context):
                raise Incomplete("programming recovery lacks the original complete general app context")
            if not _same(model, self.original):
                pending = [intent for intent in self.data["intents"] if not intent["restoring"]]
                if not pending:
                    raise Incomplete("programming cleanup has no owned case to restore")
                original_intent = pending[-1]
                case = _case(original_intent["case_id"])
                if any(intent["restoring"] and intent["id"] > original_intent["id"] for intent in self.data["intents"]):
                    raise Incomplete("programming cleanup refuses to repeat an unresolved compensation input")
                if type(fresh["witness"]["fields"].get(case["field"])) is not bool:
                    fresh = self.navigation.reconnect("programming_cleanup_case_read",
                        deadline_ns=time.monotonic_ns() + 60_000_000_000, expected_model=model, case_id=case["case_id"])
                try:
                    self.change(fresh, bool(self.original["userBytes"][case["owned_bit"][0]] & (1 << case["owned_bit"][1])),
                                case_id=case["case_id"], restoring=True)
                    fresh = self.data["intents"][-1]["reopened"]
                except BaseException:
                    # Qualification can fail after the owned original write. Do
                    # not retry input or replace its failed result: independently
                    # reread the full original equipment state and general UI.
                    if not _same(self.current(), self.original):
                        raise
                    fresh = self.navigation.reconnect("programming_cleanup_original_read",
                        deadline_ns=time.monotonic_ns() + 60_000_000_000, expected_model=self.original)
            if (not _same(self.current(), self.original) or not _same(fresh["model"], self.original)
                    or original_context is None
                    or not _same(_main_context(fresh["witness"]["fields"]), original_context)):
                raise Incomplete("original full detector model and original general app context remain unverified")
            self.driver.programming_case = None
            self.data.update(restoration="verified", restored=fresh, restoration_event_end_index=len(self.runner.replay.events))
            result = {"check": RESTORATION_CHECK, "result": "PASS", "evidence": RECOVERY_FILE,
                      "readback": deepcopy(fresh),
                      "scope": "equipment restoration: all six original bytes, full unchanged detector model, fresh query and original general app context; case UI qualification is separate"}
            self.data["restoration_result"] = result
            self.save()
            return result
        except BaseException as exc:
            self.data.update(restoration="unverified", restoration_error=type(exc).__name__)
            self.save()
            raise

    def run_case(self, baseline, case_id):
        case = _case(case_id)
        completed = self.data["case_results"]
        expected_prefix = list(self.case_ids[:len(completed)])
        if ([row.get("case_id") for row in completed] != expected_prefix
                or len(completed) >= len(self.case_ids) or case_id != self.case_ids[len(completed)]
                or any(row.get("result") != "PASS" for row in completed)
                or completed and self.data["restoration"] != "verified"
                or not _same(self.current(), self.original) or not _same(baseline["model"], self.original)):
            raise Incomplete("programming requires ordered cases with original state verified between them")
        row = {"case_id": case_id, "owned_bit": list(case["owned_bit"]), "ui_field": case["field"],
               "baseline": deepcopy(baseline), "result": "INCOMPLETE"}
        completed.append(row)
        self.save()
        failure = None
        try:
            self.driver.programming_case = case_id
            if case_id == "laser":
                baseline = self.navigation.reconnect("programming_laser_baseline",
                    deadline_ns=time.monotonic_ns() + 60_000_000_000, expected_model=self.original, case_id=case_id)
                row["baseline"] = deepcopy(baseline)
            enabled = not bool(self.original["userBytes"][case["owned_bit"][0]] & (1 << case["owned_bit"][1]))
            row["write"] = self.change(baseline, enabled, case_id=case_id)
            row["write_intent_id"] = self.data["intents"][-1]["id"]
        except BaseException as exc:
            failure = exc
            row["write"] = {"result": "FAIL" if isinstance(exc, BehaviorFailure) else "INCOMPLETE", "reason": str(exc)}
        finally:
            try:
                row["restoration"] = deepcopy(self.restore())
                restores = [intent for intent in self.data["intents"] if intent["case_id"] == case_id and intent["restoring"]]
                if restores:
                    row["restoration_intent_id"] = restores[-1]["id"]
                    row["restoration_qualification"] = deepcopy(restores[-1].get("result", {
                        "result": "INCOMPLETE", "reason": "restoration case UI transaction remains unqualified"}))
            except BaseException as exc:
                row["restoration"] = {"result": "FAIL" if isinstance(exc, BehaviorFailure) else "INCOMPLETE", "reason": str(exc)}
                failure = failure or exc
            row["event_end_index"] = len(self.runner.replay.events)
            row["result"] = ("FAIL" if any(row.get(key, {}).get("result") == "FAIL" for key in ("write", "restoration", "restoration_qualification"))
                             else "PASS" if all(row.get(key, {}).get("result") == "PASS" for key in ("write", "restoration", "restoration_qualification")) else "INCOMPLETE")
            self.save()
        if failure is not None:
            raise failure
        _require_pass(row)
        return row

    def aggregate_checks(self):
        rows, intents = self.data["case_results"], self.data["intents"]
        complete = (self.data.get("selected_cases") == list(self.case_ids)
                    and [row.get("case_id") for row in rows] == list(self.case_ids)
                    and len(intents) == 2 * len(self.case_ids)
                    and self.data.get("qualification_evidence") != "unverified")
        if complete:
            for index, case_id in enumerate(self.case_ids):
                case = _case(case_id)
                row, write, restore = rows[index], intents[index * 2], intents[index * 2 + 1]
                complete &= (row.get("owned_bit") == list(case["owned_bit"]) and row.get("ui_field") == case["field"]
                    and row.get("result") == "PASS" and row.get("write_intent_id") == write["id"]
                    and row.get("restoration_intent_id") == restore["id"]
                    and write.get("case_id") == restore.get("case_id") == case["case_id"]
                    and write.get("restoring") is False and restore.get("restoring") is True
                    and all(intent.get("status") == "verified" and intent.get("result", {}).get("result") == "PASS"
                            and intent.get("owned_bit") == list(case["owned_bit"])
                            and intent.get("ui_field") == case["field"]
                            and intent.get("save_target") == _selector_dict(_quick_selector(case["resource"], case["text"]))
                            for intent in (write, restore))
                    and _same(write.get("before_model"), self.original)
                    and _same(row.get("write"), write.get("result"))
                    and _same(row.get("restoration_qualification"), restore.get("result"))
                    and row.get("restoration_qualification", {}).get("result") == "PASS"
                    and row.get("restoration", {}).get("result") == "PASS"
                    and _same(row["restoration"].get("readback", {}).get("model"), self.original)
                    and _same(restore.get("target_user_bytes"), self.original["userBytes"]))
        result = []
        for check, key in ((CHECK, "write"), (RESTORATION_CHECK, "restoration")):
            failures = [row for row in rows if row.get(key, {}).get("result") == "FAIL"]
            status = "FAIL" if failures else "PASS" if complete else "INCOMPLETE"
            if check == RESTORATION_CHECK and self.data["restoration"] != "verified":
                status = "FAIL" if failures else "INCOMPLETE"
            result.append({"check": check, "result": status, "scope": programming_scope(self.case_ids), "required_cases": list(self.case_ids),
                           "cases": deepcopy(rows), "evidence": RECOVERY_FILE})
        return result


def restore_programming(runner):
    """Restore only the still-live owner; crash resumption is not inferred."""
    path = Path(runner.directory) / RECOVERY_FILE
    if not path.exists():
        return "not_needed"
    owner = getattr(runner, "_jbv1_programming_owner", None)
    if owner is None or runner.replay is None:
        raise Incomplete("detector programming requires its still-live admitted recovery owner")
    owner.restore()
    return owner.data["restoration"]


def run_programming(runner):
    """Use the shared owners for three independently restored programming bits."""
    from behavior_capture import ReplaySession, jbv1_programming_scenario

    if runner.journal is None:
        raise Incomplete("JBV1 programming requires the admitted DUT recovery owner")
    baseline = runner.journal.value["baseline"]
    if (baseline["device"].get("proxy_ble") is not True or baseline["obd"].get("enabled") is not False
            or baseline["slots"].get("enabled") is not False):
        raise Incomplete("programming requires saved BLE proxy, disabled OBD and disabled AutoPush")
    backend = getattr(runner.args, "android_observation", "observer")
    digest = getattr(runner.args, "android_observer_apk_sha256", None)
    device = AndroidDevice.select(runner.args.android_serial, adb=runner.args.adb or "adb",
                                  observation_backend=backend, observer_apk_sha256=digest)
    info, app = device.info(), device.package_info(PACKAGE)
    if (app.version_name, app.version_code) != SELECTED_APP_BUILD.get():
        raise Incomplete("programming adapter is not verified for this app version")
    _prepare_awake(runner, device, info, backend=backend, observer_sha256=digest)
    device.launch(PACKAGE)
    initial = device.snapshot()
    if not _disconnected_main(initial):
        raise Incomplete("programming requires the original disconnected Main screen")
    directory = Path(runner.directory) / "jbv1"
    directory.mkdir(mode=0o700, exist_ok=False)
    app_path = Path(runner.directory) / APP_RECOVERY_FILE
    atomic_json(app_path, {"schema": 1, "identity": _identity(runner.expected), "package": PACKAGE,
        "serial": info.serial, "adb": device.adb, "version_name": app.version_name, "version_code": app.version_code,
        "boot_id": info.boot_id, "observation_backend": backend, "observer_apk_sha256": digest,
        "baseline": {"connected": False, "foreground_activity": initial.foreground_activity},
        "settings_intents": [], "app_mute_intents": [], "restoration": "required", "stage": "backed_up"})
    case_ids = QUICK_CHANGE_BANDS if getattr(runner.args, "jbv1_quick_change_bands", False) else CASE_IDS
    scope = programming_scope(case_ids)
    proof = {"schema": 1, "scope": scope, "identity": _identity(runner.expected), "checks": [],
             "app_lifecycle": [], "collection_completed": False}
    path = directory / "programming.json"
    driver = ProgrammingDriver(device, directory / "android", session_id="programming-" + str(time.monotonic_ns()),
                        package=PACKAGE, read_fields=read_programming_fields)
    driver._record(initial, "original_disconnected_main")
    navigation = _Navigation(runner, driver, proof, path)
    navigation.save()
    runner.plan["jbv1"] = {"proof_file": "jbv1/programming.json", "scope": scope}
    atomic_json(Path(runner.directory) / "observations.json", runner.plan)
    owner, failure, normal = None, None, None
    try:
        normal = runner.mode("normal")
        proof["normal_before"] = normal
        replay = ReplaySession(Path(__file__).resolve().parents[2] / "tools/v1replay/.build/v1replay",
                               directory / "replay", "jbv1-programming", authored=jbv1_programming_scenario())
        runner.replay = replay
        replay.start()
        proof["initial_idle"] = replay.release_after_idle(3, pump=runner.pump)
        proof["source_complete"] = replay.wait_complete(timeout_s=10, pump=runner.pump)
        advertisements = [row for row in replay.events if row.get("state") == "advertising_state"]
        hidden = advertisements[-1] if advertisements else {}
        if not (hidden.get("hiddenAfterSubscribe") is True and hidden.get("hideAfterSubscribeConfigured") is True
                and hidden.get("displaySubscribed") is True and hidden.get("advertising") is False):
            raise Incomplete("programming upstream advertisement was not isolated before phone connection")
        proof["hidden_upstream"] = hidden
        commands = [(index, row) for index, row in enumerate(replay.events) if row.get("state") == "detector_command"]
        if (not commands or type(commands[-1][1].get("transportGeneration")) is not int
                or commands[-1][1]["transportGeneration"] < 0):
            raise Incomplete("programming has no initial upstream generation before phone connection")
        proof.update(upstream_anchor_index=commands[-1][0], upstream_anchor=deepcopy(commands[-1][1]),
                     upstream_generation=commands[-1][1]["transportGeneration"],
                     detector_before_phone=_latest_model(replay.events))
        navigation.save()
        deadline = time.monotonic_ns() + 60_000_000_000
        index = navigation.connect("programming_initial", deadline_ns=deadline)
        original = navigation.baseline("programming_original", after_event_index=index, deadline_ns=deadline,
                                       expected_model=proof["detector_before_phone"])
        if (original["wire"]["transport_generation"] != proof["upstream_generation"]
                or any(row.get("state") == "session_transport" and row.get("active") is not True
                       for row in replay.events[proof["upstream_anchor_index"] + 1:])):
            raise Incomplete("programming lost the original upstream owner during phone admission")
        binding = {"identity": _identity(runner.expected), "serial": info.serial, "boot_id": info.boot_id,
                   "package": PACKAGE, "version_name": app.version_name, "version_code": app.version_code,
                   "observer_apk_sha256": original["witness"]["observer_apk_sha256"]}
        owner = _Owner(runner, navigation, original, binding, case_ids=case_ids)
        runner._jbv1_programming_owner = owner
        proof["checks"].append({"check": SNAPSHOT_CHECK, "result": "PASS", "evidence": RECOVERY_FILE,
                                "baseline": original, "scope": "actual six-byte query, complete model and original app summary"})
        next_baseline = original
        for case_id in case_ids:
            case_result = owner.run_case(next_baseline, case_id)
            next_baseline = case_result["restoration"]["readback"]
        for result in owner.aggregate_checks():
            _require_pass(result)
        owner.data["collection_completed"] = True
        owner.save()
        proof["collection_completed"] = True
    except BaseException as exc:
        failure = exc
        proof["error"] = type(exc).__name__
        if not any(row.get("check") == CHECK for row in proof["checks"]):
            proof["checks"].append({"check": CHECK, "result": "FAIL" if isinstance(exc, BehaviorFailure) else "INCOMPLETE",
                                    "reason": str(exc)})
    finally:
        if owner is not None:
            try:
                owner.restore()
            except BaseException as exc:
                proof["collection_completed"] = False
                failure = failure or exc
            try:
                driver.revalidate_visual_observations()
                for intent in owner.data["intents"]:
                    if intent.get("status") == "verified":
                        result = owner.grade(intent, closed_ns=intent["closed_ns"], event_end_index=intent["event_end_index"])
                        if result["result"] != "PASS":
                            intent.update(result=result, status="not_verified")
                            for case_row in owner.data["case_results"]:
                                if case_row.get("case_id") == intent["case_id"]:
                                    case_row["restoration" if intent["restoring"] else "write"] = result
                                    case_row["result"] = result["result"]
                            owner.save()
                            _require_pass(result)
                owner.data["qualification_evidence"] = "verified"
                owner.save()
            except BaseException as exc:
                owner.data["qualification_evidence"] = "unverified"
                owner.save()
                proof["collection_completed"] = False
                failure = failure or exc
            proof["checks"][:] = [row for row in proof["checks"] if row.get("check") not in (CHECK, RESTORATION_CHECK)]
            proof["checks"].extend(owner.aggregate_checks())
        replay = runner.replay
        if replay is not None:
            try:
                result = replay.finish(proof["collection_completed"])
                proof["replay_sha256"] = hashlib.sha256((directory / "replay" / "behavior_replay_result.json").read_bytes()).hexdigest()
                if result.get("graceful_stop_confirmed") is True:
                    runner.replay = None
                disk = json.loads((directory / "replay" / "detector-state.json").read_text())
                if (owner is None or owner.data["restoration"] != "verified" or not _same(disk, owner.original)
                        or result.get("lifecycle_completed") is not True):
                    raise Incomplete("programming source lifecycle or flushed original detector state remains unverified")
                proof["checks"].append({"check": LIFECYCLE_CHECK, "result": "PASS", "scope": "finite authored clear completed; graceful stop flushed original modeled detector state",
                                        "state_sha256": hashlib.sha256((directory / "replay" / "detector-state.json").read_bytes()).hexdigest()})
            except BaseException as exc:
                proof["checks"].append({"check": LIFECYCLE_CHECK, "result": "INCOMPLETE", "reason": str(exc)})
                proof["collection_completed"] = False
                failure = failure or exc
        if normal is not None:
            try:
                current = runner.status()
                if any(current.get(key) != normal.get(key) for key in ("git", "image", "boot", "mode", "slot", "persist", "enabled")):
                    raise Incomplete("programming DUT identity or configuration changed before target admission")
                runner.observe_replay_target()
            except BaseException as exc:
                proof["target_observation_error"] = type(exc).__name__
                proof["collection_completed"] = False
                failure = failure or exc
        navigation.save()
        runner.checks.extend(proof["checks"])
    if failure is not None:
        raise failure
    if not proof["collection_completed"]:
        raise Incomplete("detector programming collection or restoration is incomplete")
    return []
