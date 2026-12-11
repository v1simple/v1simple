"""Owned CF stimulus, independent sweep reads and generated-cache recovery.

The existing bench owns DUT admission, the replay and Android lifecycle. This
recipe never writes sweep definitions or replaces an existing app catalog row.
"""
from __future__ import annotations

import base64
import binascii
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import re
import time
from types import SimpleNamespace

from android import AndroidControlError, AndroidDevice, OBSERVER_VERSION, Selector, parse_ui
from behavior_state import BehaviorFailure, Incomplete, atomic_json
from jbv1 import (SELECTED_APP_BUILD, Jbv1Driver, PACKAGE, RECOVERY_FILE as APP_RECOVERY_FILE, SUPPORTED_VERSION,
                  _bounds, _disconnected_main, _identity, _prepare_awake, _pump, _require_pass,
                  _selector, _wait_app, grade_state, read_v1_fields)
from jbv1_controls import _command_valid
from jbv1_programming_contract import _exact as _same, find_user_bytes_baseline
from jbv1_programming import _Navigation as _SharedNavigation
from jbv1_sweep_contract import (MAIN_KEYS, MUTATIONS, _sweeps, cf_user_bytes_target,
                                 grade_cf_restore, grade_cf_sweep_read)

RECOVERY_FILE = "jbv1-sweeps-recovery.json"
SNAPSHOT_CHECK = "jbv1_sweep_snapshot"
READ_CHECK = "jbv1_sweep_read"
RESTORATION_CHECK = "jbv1_sweep_read_restoration"
CACHE_CHECK = "jbv1_sweep_cache_cleanup"
LIFECYCLE_CHECK = "jbv1_sweep_lifecycle"
CHECKS = (SNAPSHOT_CHECK, READ_CHECK, RESTORATION_CHECK, CACHE_CHECK, LIFECYCLE_CHECK,
          "jbv1_android_restoration")
OWNED_NAME = "Unknown.G2"
OWNED_EDITOR_NAME = "Unknown"
SCOPE = "owned CF read stimulus and original two sweep definitions; no sweep writes, CF UI bit or full app-database backup"


def _one(nodes, resource, *, visible=True):
    matches = [node for node in nodes if node.package == PACKAGE and node.resource_id == resource
               and (not visible or node.visible)]
    if len(matches) != 1:
        raise Incomplete("sweep UI control is missing or ambiguous")
    return matches[0]


def _descendants(nodes, parent):
    result = []
    for index, node in enumerate(nodes):
        cursor = node.parent_index
        for _ in range(128):
            if cursor is None:
                break
            if type(cursor) is not int or not 0 <= cursor < index:
                raise Incomplete("sweep UI ancestry is not an actual bounded hierarchy")
            if cursor == parent:
                result.append(node)
                break
            cursor = nodes[cursor].parent_index
        else:
            raise Incomplete("sweep UI ancestry exceeds its read bound")
    return result


def read_catalog(snapshot):
    """Capture every complete visible table row, including timestamps."""
    if snapshot.foreground_activity != PACKAGE + "/.CustomSweepsListActivity":
        raise Incomplete("sweep catalog is not the actual supported activity")
    nodes = parse_ui(snapshot.raw_xml)
    table = _one(nodes, PACKAGE + ":id/v1SweepsListTable")
    table_index = nodes.index(table)
    rows = [(index, node) for index, node in enumerate(nodes) if node.parent_index == table_index]
    if not rows or any(node.class_name != "android.widget.TableRow" or not node.visible for _, node in rows):
        raise Incomplete("sweep catalog includes an incomplete or unobserved row")
    result, headers = [], 0
    for row_index, row in rows:
        members = _descendants(nodes, row_index)
        values = {}
        for resource, key in (("tvName", "name"), ("tvUpdated", "updated"), ("tvPushed", "pushed")):
            values[key] = _one(members, PACKAGE + ":id/" + resource).text
        if values == {"name": "Name", "updated": "Updated", "pushed": "Pushed"}:
            headers += 1
            if row.clickable or row.long_clickable:
                raise Incomplete("sweep catalog header unexpectedly authorizes an action")
            continue
        if (not values["name"] or not re.fullmatch(r"\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}", values["updated"])
                or not row.enabled or not row.clickable or not row.long_clickable):
            raise Incomplete("sweep catalog row lacks its complete name, timestamp and selected actions")
        result.append(values)
    if headers != 1 or len({row["name"] for row in result}) != len(result):
        raise Incomplete("sweep catalog header or row names are ambiguous")
    return result


def read_editor(snapshot):
    """Read all six original fields; this route never invokes Save."""
    if snapshot.foreground_activity != PACKAGE + "/.CustomSweepsActivity":
        raise Incomplete("sweep editor is not the actual supported activity")
    nodes = parse_ui(snapshot.raw_xml)
    name = _one(nodes, PACKAGE + ":id/etName").text
    if not name or len(name) > 128:
        raise Incomplete("existing sweep editor has no complete observed name")
    ranges = []
    for index in range(1, 7):
        values = []
        for prefix in ("etLower", "etUpper"):
            text = _one(nodes, PACKAGE + ":id/" + prefix + str(index)).text
            if text == "0":
                value = 0
            elif re.fullmatch(r"(?:0|[1-9][0-9]?)\.[0-9]{3}", text):
                whole, fraction = text.split(".")
                value = int(whole) * 1000 + int(fraction)
            else:
                raise Incomplete("sweep editor has a partial or unsupported numeric field")
            if not 0 < value <= 65535 and text != "0":
                raise Incomplete("sweep editor edge is outside its canonical GHz field")
            values.append(value)
        if values != [0, 0] and not 0 < values[0] < values[1]:
            raise Incomplete("sweep editor edges are incomplete or reversed")
        ranges.append({"index": index - 1, "lowerMHz": values[0], "upperMHz": values[1]})
    return {"name": name, "ranges": ranges}


def read_current_sweeps(snapshot):
    """Decode the actual one-based integer-MHz table, independently of a model."""
    if snapshot.foreground_activity != PACKAGE + "/.V1Screen":
        raise Incomplete("Current Sweeps is not in the actual V1 screen")
    nodes = parse_ui(snapshot.raw_xml)
    title = _one(nodes, PACKAGE + ":id/tvMessageTitle")
    if title.text != "Current Sweeps":
        raise Incomplete("Current Sweeps has no unique positive title")
    message = _one(nodes, PACKAGE + ":id/tvMessage")
    result = []
    for index, line in enumerate(message.text.splitlines(), 1):
        match = re.fullmatch(r"([1-6]):  ([0-9]{1,5}) - ([0-9]{1,5})", line)
        if match is None or int(match[1]) != index or not 0 < int(match[2]) < int(match[3]) <= 65535:
            raise Incomplete("Current Sweeps is partial, reordered or outside the supported MHz table")
        result.append({"index": index - 1, "lowerMHz": int(match[2]), "upperMHz": int(match[3])})
    if not result:
        raise Incomplete("Current Sweeps is empty")
    return result


def read_delete_confirmation(snapshot):
    if snapshot.foreground_activity != PACKAGE + "/.CustomSweepsListActivity":
        raise Incomplete("sweep Delete confirmation is outside its catalog activity")
    nodes = parse_ui(snapshot.raw_xml)
    prompt = _one(nodes, PACKAGE + ":id/tvPrompt").text
    match = re.fullmatch(r"Delete (.+)\?", prompt)
    if match is None or not match[1] or len(match[1]) > 128:
        raise Incomplete("sweep Delete prompt has no complete observed name")
    for resource, text in (("btOK", "OK"), ("btCancel", "CANCEL")):
        button = _one(nodes, PACKAGE + ":id/" + resource)
        if button.text != text or not button.enabled or not button.clickable:
            raise Incomplete("sweep Delete confirmation is incomplete or has unsupported controls")
    return {"name": match[1], "prompt": prompt}


def push_chooser_controls():
    return tuple(_selector(resource, text=text, class_name="android.widget.Button", clickable=True, enabled=enabled)
                 for resource, text, enabled in (("btCancel", "CANCEL", True), ("btProfiles", "PROFILES", True),
                                                 ("btSweeps", "SWEEPS", True), ("btOK", "PUSH", False)))


def is_push_chooser(snapshot):
    if snapshot.foreground_activity != PACKAGE + "/.V1Screen":
        return False
    nodes = parse_ui(snapshot.raw_xml)
    for selector in push_chooser_controls():
        matches = [n for n in nodes if n.package == PACKAGE and n.visible and n.resource_id == selector.resource_id]
        if len(matches) != 1 or not selector.matches(matches[0]) or (selector.enabled and 16 not in matches[0].action_ids):
            return False
    return True


def read_fields(snapshot):
    if is_push_chooser(snapshot):
        return {"screen": "sweep_push_chooser"}
    for screen, reader, key in (("sweeps_catalog", read_catalog, "catalog"), ("sweeps_editor", read_editor, "sweep_editor"),
                                ("delete_sweep_confirmation", read_delete_confirmation, "delete_confirmation"),
                                ("current_sweeps", read_current_sweeps, "current_sweeps")):
        try:
            return {"screen": screen, key: reader(snapshot)}
        except Incomplete:
            pass
    fields = read_v1_fields(snapshot)
    nodes = parse_ui(snapshot.raw_xml)
    matches = [node for node in nodes if _selector("tvProfileSweeps").matches(node)]
    if len(matches) == 1:
        fields["programming_profile_label"] = matches[0].text
    fields["quick_cf_visible"] = all(len([node for node in nodes if _selector(resource, text=text,
        class_name="android.widget.TextView", enabled=True, clickable=True).matches(node)]) == 1
        for resource, text in (("tvCF", "CF"), ("tvClose", "CLOSE"), ("tvX", "X")))
    return fields


def _catalog_baseline(rows):
    if len(rows) != 2 or any(row["name"] == OWNED_NAME for row in rows):
        raise Incomplete("this sweep-cache slice requires two original named rows and no generated Unknown.G2")
    return deepcopy(rows)


def _catalog_rows(capture):
    rows = capture.get("fields", {}).get("catalog")
    if capture.get("fields", {}).get("screen") != "sweeps_catalog" or not isinstance(rows, list):
        raise Incomplete("sweep catalog capture is incomplete or ambiguous")
    return rows


def _owned_cache(original, rows, editor, sweeps, *, previous=None):
    owned = [row for row in rows if row["name"] == OWNED_NAME]
    others = [row for row in rows if row["name"] != OWNED_NAME]
    expected_ranges = deepcopy(sweeps) + [{"index": index, "lowerMHz": 0, "upperMHz": 0} for index in range(len(sweeps), 6)]
    if (len(owned) != 1 or len(rows) != len(original) + 1 or not _same(others, original)
            or editor.get("name") != OWNED_EDITOR_NAME or not _same(editor.get("ranges"), expected_ranges)
            or previous is not None and (not _same(rows, previous["catalog"]) or not _same(editor, previous["editor"]))):
        raise Incomplete("generated sweep cache is missing, changed, duplicated or differs from its owned original body")
    return {"catalog": deepcopy(rows), "row": deepcopy(owned[0]), "editor": deepcopy(editor)}


def _cf_selector():
    return _selector("tvCF", text="CF", class_name="android.widget.TextView", visible=True, enabled=True, clickable=True)


def _zero_touch_target_change(error, action, driver, context):
    """Only an admitted completed precondition failure can refresh the target."""
    if not isinstance(error, AndroidControlError) or error.code != "controller_rejected_or_uncertain":
        return False
    receipt = dict(error.control_receipt)
    if receipt.get("control_error") not in ("target_changed", "target_not_unique"):
        return False
    expected = {"response_admitted": True, "action_attempted": "false",
        "accepted": "unknown", "control_action": "validated_area_double_tap", "input_method": "validated_area_double_tap",
        "control_protocol": "4", "control_version": OBSERVER_VERSION, "action_id": "0",
        "target_role": "noninteractive_area", "context_validated": "false", "context_count": "3", "tap_count_requested": "2",
        "before_ns": "0", "action_start_ns": "0", "action_end_ns": "0"}
    for event in ("tap1_down", "tap1_up", "tap2_down", "tap2_up"):
        expected.update({event + "_attempts": "0", event + "_accepted": "unknown",
                         **{event + suffix: "0" for suffix in ("_start_ns", "_end_ns", "_uptime_ms")}})
    if any(not _same(receipt.get(key), value) for key, value in expected.items()):
        return False
    snapshot = error.snapshot
    sources = [row for row in driver.observations if row.get("source_id") == action.get("source_id")]
    if snapshot is None or len(sources) != 1 or not isinstance(error.raw_control_response, str):
        return False
    source, raw = sources[0], action.get("raw_source") or {}
    xml = snapshot.raw_xml.encode() if isinstance(snapshot.raw_xml, str) else snapshot.raw_xml
    if (action.get("outcome") != "error" or action.get("error_code") != error.code
            or action.get("input_method") != "validated_area_double_tap"
            or not _same(action.get("control_receipt"), receipt)
            or not _same(action.get("host_bounds_ns"), [error.host_start_ns, error.host_end_ns])
            or not _bounds(action.get("host_bounds_ns"))
            or action.get("session_id") != driver.session_id or action.get("boot_id") != driver.boot_id
            or source.get("boot_id") != driver.boot_id or snapshot.boot_id != driver.boot_id
            or snapshot.foreground_activity != PACKAGE + "/.V1Screen"
            or source.get("foreground_activity") != snapshot.foreground_activity
            or not re.fullmatch(r"[0-9a-f]{64}", receipt.get("observer_apk_sha256", ""))
            or receipt.get("observer_apk_sha256") != driver.device.observer_apk_sha256
            or receipt.get("observer_apk_sha256") != snapshot.observer_apk_sha256
            or source.get("observer_apk_sha256") != snapshot.observer_apk_sha256
            or not re.fullmatch(r"[0-9a-f]{32}", receipt.get("request", ""))
            or raw.get("sha256") != hashlib.sha256(xml).hexdigest()
            or raw.get("sha256") != source.get("ui_xml_sha256")
            or raw.get("host_bounds_ns") != source.get("host_bounds_ns")
            or not _bounds(source.get("host_bounds_ns")) or source["host_bounds_ns"][1] > action["host_bounds_ns"][0]
            or raw.get("boot_id") != driver.boot_id or raw.get("foreground_activity") != snapshot.foreground_activity
            or action.get("raw_control_response", {}).get("sha256") != hashlib.sha256(error.raw_control_response.encode()).hexdigest()):
        return False
    try:
        payload = json.loads(base64.b64decode(receipt["request_target_base64"], validate=True))
        if not isinstance(payload, dict):
            return False
        selector = _selector("llSettings", class_name="android.widget.LinearLayout")
        nodes = parse_ui(snapshot.raw_xml)
        targets = [node for node in nodes if selector.matches(node)]
        if len(targets) != 1 or type(payload.get("target_steps")) is not int or payload["target_steps"] != 0:
            return False
        def description(node):
            return {key: node.attributes.get(key, "") for key in ("package", "resource-id", "text", "content-desc", "class", "bounds")}
        target = targets[0]
        actual = action.get("target") or {}
        return (_same(payload.get("selector"), {key: value for key, value in vars(selector).items() if value is not None})
            and isinstance(payload.get("path"), list) and _same(payload["path"][0], description(target))
            and actual.get("resource_id") == target.resource_id and actual.get("bounds") == list(target.bounds)
            and _same(payload.get("context"), [{"selector": {key: value for key, value in vars(item).items() if value is not None},
                    "description": description(next(node for node in nodes if item.matches(node))),
                    "checkable": next(node for node in nodes if item.matches(node)).checkable,
                    "checked": next(node for node in nodes if item.matches(node)).checked} for item in context])
            and all(len([node for node in nodes if item.matches(node)]) == 1 for item in context))
    except (KeyError, ValueError, TypeError, IndexError, StopIteration, binascii.Error):
        return False


def _latest(events):
    rows = [row for row in events if row.get("state") == "detector_command"]
    if not rows:
        raise Incomplete("sweep recipe has no actual complete detector callback")
    model = rows[-1]["modelState"]
    try:
        cf_user_bytes_target(model, enabled=True)
    except (ValueError, TypeError, KeyError) as exc:
        raise Incomplete("sweep recipe has no supported complete detector model") from exc
    return deepcopy(model)


class _Navigation(_SharedNavigation):
    """Reuse the same cold-process/Connect owner, with sweep-only UI reads."""
    def baseline(self, label, *, after_event_index, deadline_ns, expected_model=None):
        def judge(*, deadline_ns, observed_until_ns=None):
            row = self.driver.observations[-1]
            try:
                model = _latest(self.runner.replay.events)
                if expected_model is not None and not _same(model, expected_model):
                    raise Incomplete("sweep read model differs from its original or owned target")
                wire = find_user_bytes_baseline(self.runner.replay.events, model,
                    before_ns=row["host_bounds_ns"][0], after_event_index=after_event_index)
                fields = row["fields"]
                if (fields.get("screen") != "v1" or fields.get("connected") is not True
                        or fields.get("device_generation") != "GN2"
                        or any(not isinstance(fields.get(key), str) or not fields[key] for key in MAIN_KEYS[3:])):
                    raise Incomplete("sweep recipe lacks complete positive main-screen context")
            except Incomplete as exc:
                return {"result": "INCOMPLETE", "reason": str(exc)}
            return {"result": "PASS", "witness": row, "model": model, "wire": wire}
        result = _wait_app(self.runner, self.driver, None, start_ns=time.monotonic_ns(),
                           deadline_ns=deadline_ns, label=label, judge=judge)
        self.save()
        _require_pass(result)
        return result

    def cold_main(self, label):
        before = self.device.process_state(PACKAGE)
        receipt = {"label": label, "before": before, "host_start_ns": time.monotonic_ns()}
        self.proof["app_lifecycle"].append(receipt)
        self.save()
        self.device.force_stop(PACKAGE)
        receipt["stopped"] = self.device.process_state(PACKAGE)
        self.save()
        if receipt["stopped"].get("pid") is not None or receipt["stopped"].get("returncode") != 1:
            raise Incomplete("sweep catalog navigation did not stop the app process")
        self.device.launch(PACKAGE)
        receipt["launched"] = self.device.process_state(PACKAGE)
        receipt["host_end_ns"] = time.monotonic_ns()
        self.save()
        if (receipt["launched"].get("pid") is None or receipt["launched"].get("returncode") != 0
                or before.get("pid") is not None and before["pid"] == receipt["launched"]["pid"]
                or any(row.get("boot_id") != self.driver.boot_id for row in (before, receipt["stopped"], receipt["launched"]))):
            raise Incomplete("sweep catalog navigation did not establish a fresh same-boot process")
        return self.wait({"screen": "main", "connected": False}, label + "_main",
                         start_ns=receipt["host_start_ns"], deadline_ns=time.monotonic_ns() + 30_000_000_000)

    def catalog(self, label, *, cold=True):
        if cold:
            self.cold_main(label)
        self.driver.semantic_click(label + "_menu", _selector("btOptions", clickable=True))
        action = self.driver.semantic_click(label + "_sweeps", _selector("tvSweeps", clickable=True))
        return self.wait({"screen": "sweeps_catalog"}, label + "_catalog",
                         start_ns=action["host_bounds_ns"][1], deadline_ns=time.monotonic_ns() + 30_000_000_000)

    def editor(self, catalog, label):
        rows = catalog["fields"]["catalog"]
        if len([row for row in rows if row["name"] == OWNED_NAME]) != 1:
            raise Incomplete("owned sweep editor target is missing or ambiguous")
        action = self.driver.semantic_click(label + "_editor", _selector("tvName", text=OWNED_NAME,
            class_name="android.widget.TextView"), clickable_ancestor=True)
        editor = self.wait({"screen": "sweeps_editor"}, label + "_body",
                           start_ns=action["host_bounds_ns"][1], deadline_ns=time.monotonic_ns() + 30_000_000_000)
        action = self.driver.tap(label + "_discard_editor", Selector(package=PACKAGE, content_desc="Navigate up",
            class_name="android.widget.ImageButton", enabled=True, visible=True, clickable=True))
        after = self.wait({"screen": "sweeps_catalog"}, label + "_returned_catalog",
                          start_ns=action["host_bounds_ns"][1], deadline_ns=time.monotonic_ns() + 30_000_000_000)
        if not _same(after["fields"]["catalog"], rows):
            raise Incomplete("read-only sweep editor navigation changed a catalog row")
        return editor, after

    def open_quick(self, before, *, deadline_ns):
        fields = before["fields"]
        context = tuple(_selector(resource, text=text) for resource, text in (
            ("tvJBV1info", fields["app_info"]), ("tvV1C", "GN2"),
            ("tvProfileSweeps", fields["programming_profile_label"])))
        action = self.hold_quick_area("open_cf_quick_change", before, context, deadline_ns)
        receipt = action.get("control_receipt") or {}
        self.save()
        if receipt.get("command_completed") is not True or receipt.get("transport_outcome") != "command_completed":
            raise Incomplete("CF popup has no completed explicit area-hold navigation")
        return self.wait({"quick_cf_visible": True}, "cf_quick_change",
                         start_ns=action["host_bounds_ns"][1], deadline_ns=deadline_ns)

    def wait_read_dialog(self, *, start_ns, deadline_ns):
        first = len(self.driver.observations)

        def judge(*, deadline_ns, observed_until_ns=None):
            rows = self.driver.observations[first:]
            screen = "current_sweeps"
            if rows and rows[-1]["fields"].get("screen") == "sweep_push_chooser":
                screen = "sweep_push_chooser"
            result = grade_state(rows, {"screen": screen}, session_id=self.driver.session_id,
                                 boot_id=self.driver.boot_id, package=PACKAGE, start_ns=start_ns,
                                 deadline_ns=deadline_ns, observed_until_ns=observed_until_ns,
                                 check="current_sweeps_dialog")
            if result["result"] == "FAIL":
                return {**result, "result": "INCOMPLETE", "reason": "JBV1 never opened a supported sweep read dialog"}
            return result

        report = _wait_app(self.runner, self.driver, None, label="current_sweeps_dialog",
                           start_ns=start_ns, deadline_ns=deadline_ns, judge=judge)
        self.save()
        _require_pass(report)
        return report["witness"]

    def cancel_read_chooser(self, navigation, action, observed, expected, deadline_ns):
        baseline = _latest([event for event in self.runner.replay.events
                            if event.get("hostMonotonicNs", 0) <= action["host_bounds_ns"][0]])
        if not _same(_latest(self.runner.replay.events), baseline):
            raise Incomplete("Detector model changed before read-only sweep chooser cancellation")
        cancel, profiles, sweeps, _ = push_chooser_controls()
        dismissed = self.driver.semantic_click("cancel_sweep_push_chooser", cancel,
            context=(profiles, sweeps), snapshot_ready=is_push_chooser, deadline_ns=deadline_ns)
        navigation["chooser_cancel"] = {"source_id": observed["source_id"],
                                       "action_index": len(self.driver.actions) - 1}
        self.save()
        row = self.wait(expected, "main_after_sweep_chooser_cancel",
                        start_ns=dismissed["host_bounds_ns"][1], deadline_ns=deadline_ns)
        if not _same(_latest(self.runner.replay.events), baseline):
            raise Incomplete("Detector model changed during read-only sweep chooser cancellation")
        return row

    def show_current(self, *, deadline_ns):
        row = self.driver.observe("before_current_sweeps", deadline_ns=deadline_ns)
        if row["fields"].get("screen") == "current_sweeps":
            return row
        if row["fields"].get("quick_cf_visible") is True:
            action = self.driver.semantic_click("close_cf_popup", _selector("tvClose", text="CLOSE", clickable=True))
            row = self.wait({"screen": "v1", "connected": True}, "main_before_current_sweeps",
                            start_ns=action["host_bounds_ns"][1], deadline_ns=deadline_ns)
        if "current_sweeps_navigation" in self.proof:
            raise Incomplete("Current Sweeps navigation already consumed its once-only gesture admission")
        expected = {key: row["fields"].get(key) for key in MAIN_KEYS}
        navigation = {"original_deadline_ns": deadline_ns, "controller_attempts": [], "refresh_used": False}
        self.proof["current_sweeps_navigation"] = navigation
        self.save()
        # At most one proven zero-touch layout refresh and one alternate-dialog
        # cancellation. Both retain the original deadline and may only redisplay a read.
        for attempt in range(3):
            fields = row["fields"]
            if (fields.get("screen") != "v1" or fields.get("connected") is not True or fields.get("device_generation") != "GN2"
                    or any(not isinstance(fields.get(key), str) or not fields[key] for key in MAIN_KEYS[3:])
                    or any(not _same(fields.get(key), expected[key]) for key in MAIN_KEYS)):
                raise Incomplete("Current Sweeps refresh lacks the same positive Main/version/GN2/profile context")
            context = tuple(_selector(resource, text=text) for resource, text in (
                ("tvJBV1info", fields["app_info"]), ("tvV1C", "GN2"),
                ("tvProfileSweeps", fields["programming_profile_label"])))
            count = len(self.driver.actions)
            navigation["controller_attempts"].append({"source_id": row["source_id"], "action_index": count})
            self.save()
            if time.monotonic_ns() >= deadline_ns:
                raise Incomplete("Current Sweeps original deadline elapsed before read navigation")
            try:
                action = self.driver.validated_area_double_tap("show_current_sweeps" + ("_rediscovered" if attempt else ""),
                    _selector("llSettings", class_name="android.widget.LinearLayout"), context=context, deadline_ns=deadline_ns)
            except AndroidControlError as exc:
                self.save()
                actions = self.driver.actions[count:]
                if len(actions) != 1:
                    raise
                if exc.code == "dispatched_double_tap_dwell_exceeded":
                    receipt = exc.control_receipt
                    action = actions[0]
                    if (receipt.get("response_admitted") is not True or receipt.get("action_attempted") is not True
                            or receipt.get("accepted") is not True or "source_capture_error" in action
                            or not all(action.get(key) for key in ("source_id", "raw_source", "raw_control_response"))):
                        raise
                else:
                    if navigation["refresh_used"] or not _zero_touch_target_change(exc, actions[0], self.driver, context):
                        raise
                    navigation.update(refresh_used=True, first_error=exc.code, zero_touch_request=exc.control_receipt["request"])
                    self.save()
                    row = self.driver.observe("current_sweeps_precondition_refresh", deadline_ns=deadline_ns)
                    if (not _bounds(row.get("host_bounds_ns")) or row["host_bounds_ns"][0] < actions[0]["host_bounds_ns"][1]
                            or row["host_bounds_ns"][1] > deadline_ns or row.get("source_id") == actions[0].get("source_id")
                            or row.get("boot_id") != self.driver.boot_id
                            or row.get("observer_apk_sha256") != actions[0]["control_receipt"]["observer_apk_sha256"]):
                        raise Incomplete("Current Sweeps precondition refresh is stale, late or from another Android identity")
                    navigation["refreshed_source_id"] = row["source_id"]
                    self.save()
                    if row["fields"].get("screen") == "current_sweeps":
                        return row
                    continue
            if not _bounds(action.get("host_bounds_ns")) or action["host_bounds_ns"][1] > deadline_ns:
                raise Incomplete("Current Sweeps input completed outside the original response deadline")
            self.save()
            dialog = self.wait_read_dialog(start_ns=action["host_bounds_ns"][1], deadline_ns=deadline_ns)
            if dialog["fields"]["screen"] == "current_sweeps":
                # The product grader independently checks the actual table, wire readback,
                # identity and provenance. The input's recorded timing cannot prove any of them.
                return dialog
            if dialog["fields"]["screen"] != "sweep_push_chooser" or "chooser_cancel" in navigation:
                raise Incomplete("Current Sweeps read has no remaining supported navigation")
            row = self.cancel_read_chooser(navigation, action, dialog, expected, deadline_ns)
        raise Incomplete("Current Sweeps read-only navigation exhausted its attempts")


class _Owner:
    def __init__(self, runner, navigation, initial, catalog, binding):
        self.runner, self.navigation, self.driver = runner, navigation, navigation.driver
        self.proof, self.path = navigation.proof, Path(runner.directory) / RECOVERY_FILE
        if self.path.exists():
            raise Incomplete("sweep recipe ownership already exists")
        self.original = deepcopy(initial["model"])
        try:
            _sweeps(self.original)
        except ValueError as exc:
            raise Incomplete("sweep recipe requires the original complete two-slot fixture") from exc
        if (not self.original["userBytes"][1] & 8 or not self.original["userBytes"][1] & 1
                or initial["witness"]["fields"].get("programming_profile_label") != "Unknown"):
            raise Incomplete("this sweep slice needs original CF disabled, USA and generated main profile")
        if (not any(_same(row, catalog) for row in self.driver.observations)
                or not any(_same(row, initial["witness"]) for row in self.driver.observations)
                or catalog["host_bounds_ns"][1] > initial["witness"]["host_bounds_ns"][0]):
            raise Incomplete("sweep original catalog and main baseline are not ordered source observations")
        rows = _catalog_baseline(_catalog_rows(catalog))
        self.data = {"schema": 1, "scope": SCOPE, "binding": deepcopy(binding), "original_model": self.original,
            "baseline": deepcopy(initial), "original_catalog": rows, "catalog_baseline": deepcopy(catalog),
            "generation": initial["wire"]["transport_generation"], "intents": [],
            "protocol_restoration": "required", "cache_cleanup": "required", "restoration": "required"}
        self.save()

    def save(self):
        self.data.update(observations=deepcopy(self.driver.observations), actions=deepcopy(self.driver.actions))
        atomic_json(self.path, self.data)
        self.proof["sweeps"] = deepcopy(self.data)
        self.navigation.save()

    def _owned_request(self, action):
        """Bind compensation to the actual pre-input source, even without a reply."""
        receipt = action.get("control_receipt") or {}
        sources = [row for row in self.driver.observations if row.get("source_id") == action.get("source_id")]
        if len(sources) != 1:
            return False
        source, raw = sources[0], action.get("raw_source") or {}
        if (action.get("input_method") != "semantic_click" or receipt.get("control_action") != "click"
                or action.get("session_id") != self.driver.session_id or action.get("boot_id") != self.driver.boot_id
                or not _bounds(action.get("host_bounds_ns")) or source["host_bounds_ns"][1] > action["host_bounds_ns"][0]
                or source["fields"].get("quick_cf_visible") is not True
                or receipt.get("observer_apk_sha256") != source.get("observer_apk_sha256")
                or any(not _same(raw.get(key), source.get(field)) for key, field in (
                    ("sha256", "ui_xml_sha256"), ("host_bounds_ns", "host_bounds_ns"),
                    ("boot_id", "boot_id"), ("foreground_activity", "foreground_activity")))):
            return False
        admitted = all(receipt.get(key) is True for key in ("response_admitted", "action_attempted", "accepted"))
        uncertain = (action.get("outcome") == "error" and action.get("error_code") == "uncertain_dispatch"
                     and receipt.get("response_admitted") is False
                     and "action_attempted" not in receipt and "accepted" not in receipt)
        if not admitted and not uncertain:
            return False
        try:
            payload = json.loads(base64.b64decode(receipt["request_target_base64"], validate=True))
            if (not isinstance(payload, dict) or not isinstance(payload.get("path"), list)
                    or not payload["path"] or not isinstance(payload["path"][0], dict)
                    or not isinstance(action.get("target"), dict)):
                return False
            target = payload["path"][0]
            actual = action["target"]
            bounds = actual["bounds"]
            selector = {key: value for key, value in vars(_cf_selector()).items() if value is not None}
            return (len(payload["path"]) >= 1 and _same(payload["selector"], selector)
                and type(payload.get("target_steps")) is int and payload["target_steps"] == 0
                and not payload.get("clickable_ancestor")
                and not payload.get("checkable_target") and payload.get("guard") is None
                and not payload.get("context") and target.get("package") == PACKAGE
                and target.get("resource-id") == PACKAGE + ":id/tvCF" and target.get("text") == "CF"
                and target.get("class") == "android.widget.TextView"
                and actual.get("resource_id") == target["resource-id"] and actual.get("text") == target["text"]
                and actual.get("content_desc") == target["content-desc"]
                and isinstance(bounds, list) and len(bounds) == 4 and all(type(value) is int for value in bounds)
                and target.get("bounds") == f"[{bounds[0]},{bounds[1]}][{bounds[2]},{bounds[3]}]")
        except (KeyError, ValueError, TypeError, IndexError, binascii.Error):
            return False

    def current(self):
        _pump(self.runner)
        return self._source_model(self.runner.replay.events)

    def _source_model(self, events):
        """Audit the complete owned history, including untimed retirements."""
        start = self.proof["upstream_anchor_index"]
        anchor = events[start]
        model = deepcopy(self.original)
        sequence, when = anchor["commandSequence"], anchor["hostMonotonicNs"]
        for index, row in enumerate(events[start + 1:], start + 1):
            if row.get("state") == "session_transport" and row.get("active") is not True:
                raise Incomplete("sweep upstream transport retired during the owned case")
            if row.get("state") != "detector_command":
                continue
            if (type(row.get("transportGeneration")) is not int or row["transportGeneration"] != self.data["generation"]
                    or type(row.get("commandSequence")) is not int or row["commandSequence"] != sequence + 1
                    or type(row.get("hostMonotonicNs")) is not int or row["hostMonotonicNs"] < when):
                raise Incomplete("sweep source callback order or generation changed")
            if row.get("commandID") == 0x13 and row.get("accepted") is True:
                matched = []
                for position, intent in enumerate(self.data["intents"]):
                    action = intent.get("action", {})
                    following = self.data["intents"][position + 1:]
                    end = following[0]["event_start_index"] if following else len(events)
                    if intent.get("status") == "verified":
                        end = min(end, intent.get("sealed_event_end_index", intent["event_end_index"]))
                    if (intent["event_start_index"] <= index < end and _bounds(action.get("host_bounds_ns"))
                            and self._owned_request(action)
                            and action.get("value") is intent["enabled"]
                            and action.get("session_id") == self.driver.session_id and action.get("boot_id") == self.driver.boot_id
                            and action.get("target", {}).get("resource_id") == PACKAGE + ":id/tvCF"
                            and row["hostMonotonicNs"] >= max(intent["pending_ns"], action["host_bounds_ns"][0])
                            and _same(intent["before_model"], model)
                            and _command_valid(row, 0x13, bytes(intent["target_user_bytes"]))):
                        matched.append(intent)
                if len(matched) != 1:
                    raise Incomplete("sweep recovery refuses an unowned or stale user-byte write")
                model = {**deepcopy(self.original), "userBytes": deepcopy(matched[0]["target_user_bytes"])}
            elif row.get("commandID") in MUTATIONS | {0x13}:
                raise Incomplete("sweep recipe refuses a sweep write or another detector mutation")
            if not _same(row.get("modelState"), model):
                raise Incomplete("sweep recipe refuses changed nonowned model state")
            sequence, when = row["commandSequence"], row["hostMonotonicNs"]
        return model

    def input(self, enabled, baseline):
        if len(self.data["intents"]) >= (1 if enabled else 2):
            raise Incomplete("CF input is once only; an unresolved mutation is not retried")
        model = self.current()
        if not _same(model, baseline["model"]):
            raise Incomplete("CF input lacks its fresh actual source baseline")
        expected = cf_user_bytes_target(self.original, enabled=enabled)
        if expected == model["userBytes"]:
            raise Incomplete("CF input would not change its admitted original or owned state")
        self.navigation.open_quick(baseline["witness"], deadline_ns=time.monotonic_ns() + 45_000_000_000)
        intent = {"enabled": enabled, "before_model": deepcopy(model), "target_user_bytes": expected,
            "pending_ns": time.monotonic_ns(), "event_start_index": len(self.runner.replay.events), "status": "intent_recorded"}
        self.data["intents"].append(intent)
        self.data["protocol_restoration"] = self.data["restoration"] = "required"
        self.save()
        count = len(self.driver.actions)
        try:
            action = self.driver.semantic_click("cf_on" if enabled else "cf_off", _cf_selector(), value=enabled)
            intent.update(action=deepcopy(action), response_deadline_ns=action["host_bounds_ns"][1] + 45_000_000_000)
            self.save()
            while time.monotonic_ns() < intent["response_deadline_ns"]:
                _pump(self.runner)
                writes = [row for row in self.runner.replay.events[intent["event_start_index"]:]
                          if row.get("state") == "detector_command" and row.get("commandID") == 0x13]
                if any(not _command_valid(row, 0x13, bytes(expected)) for row in writes):
                    raise BehaviorFailure("CF input produced a rejected or different actual user-byte write")
                if _same(self.current(), {**self.original, "userBytes": expected}):
                    break
                self.runner.wait(.05)
            else:
                raise Incomplete("CF input has no actual owned 13 callback before its original response deadline")
            return intent
        except BaseException as exc:
            if len(self.driver.actions) > count:
                intent.setdefault("action", deepcopy(self.driver.actions[count]))
            if _bounds(intent.get("action", {}).get("host_bounds_ns")):
                intent.setdefault("response_deadline_ns", intent["action"]["host_bounds_ns"][1] + 45_000_000_000)
            intent.update(error=type(exc).__name__, status="not_verified")
            self.save()
            raise

    def read(self):
        intent = self.input(True, self.data["baseline"])
        try:
            self.navigation.show_current(deadline_ns=intent["response_deadline_ns"])
            result = _wait_app(self.runner, self.driver, None, start_ns=intent["action"]["host_bounds_ns"][1],
                deadline_ns=intent["response_deadline_ns"], label="fresh_cf_sweeps", judge=lambda **window: grade_cf_sweep_read(
                    self.runner.replay.events, self.data["baseline"]["witness"], intent["action"], self.driver.observations,
                    original_model=self.original, baseline_event_index=self.data["baseline"]["wire"]["baseline_event_index"],
                    input_target={key: value for key, value in vars(_cf_selector()).items() if value is not None}, **window))
            _pump(self.runner)
            intent.update(closed_ns=time.monotonic_ns(), event_end_index=len(self.runner.replay.events), result=result,
                          status="verified" if result["result"] == "PASS" else "not_verified")
            self.save()
            _require_pass(result)
            return result
        except BaseException as exc:
            intent.setdefault("closed_ns", time.monotonic_ns())
            intent.setdefault("event_end_index", len(self.runner.replay.events))
            intent.update(error=type(exc).__name__, status="not_verified")
            self.save()
            raise

    def capture_cache(self):
        catalog = self.navigation.catalog("owned_sweep_cache")
        rows = _catalog_rows(catalog)
        if _same(rows, self.data["original_catalog"]):
            self.data["cache_absent_capture"] = catalog
            self.save()
            return None
        editor, after = self.navigation.editor(catalog, "owned_sweep_cache")
        claim = _owned_cache(self.data["original_catalog"], after["fields"]["catalog"], editor["fields"]["sweep_editor"],
            self.original["sweepDefinitions"], previous=self.data.get("owned_cache"))
        claim.update(catalog_capture=deepcopy(after), editor_capture=deepcopy(editor))
        self.data["owned_cache"] = claim
        self.save()
        return claim

    def restore_live(self):
        if self.data["protocol_restoration"] == "verified":
            if not _same(self.current(), self.original):
                raise Incomplete("sweep source changed after its verified original restoration")
            return self.data["restore_result"]
        model = self.current()
        if not _same(model, self.original):
            fresh = self.navigation.reconnect("cf_restore_entry", deadline_ns=time.monotonic_ns() + 60_000_000_000,
                                              expected_model=model)
            try:
                intent = self.input(False, fresh)
                self.navigation.reconnect("cf_original_readback", deadline_ns=intent["response_deadline_ns"],
                                           expected_model=self.original)
                result = _wait_app(self.runner, self.driver, None, start_ns=intent["action"]["host_bounds_ns"][1],
                    deadline_ns=intent["response_deadline_ns"], label="cf_original_verified", judge=lambda **window: grade_cf_restore(
                        self.runner.replay.events, self.data["baseline"]["witness"], self.data["intents"][0]["action"],
                        intent["action"], self.driver.observations, original_model=self.original,
                        baseline_event_index=self.data["baseline"]["wire"]["baseline_event_index"],
                        input_target={key: value for key, value in vars(_cf_selector()).items() if value is not None}, **window))
                _pump(self.runner)
                intent.update(closed_ns=time.monotonic_ns(), event_end_index=len(self.runner.replay.events), result=result,
                              status="verified" if result["result"] == "PASS" else "not_verified")
                self.save()
                _require_pass(result)
            except BaseException as exc:
                intents = [row for row in self.data["intents"] if row["enabled"] is False]
                deadline = intents[-1].get("response_deadline_ns", 0) if intents else 0
                while not _same(self.current(), self.original) and time.monotonic_ns() < deadline:
                    self.runner.wait(.05)
                if not _same(self.current(), self.original):
                    raise
                recovered = self.navigation.reconnect("cf_uncertain_original_read", deadline_ns=time.monotonic_ns() + 60_000_000_000,
                                                       expected_model=self.original)
                if any(not _same(recovered["witness"]["fields"].get(key), self.data["baseline"]["witness"]["fields"][key]) for key in MAIN_KEYS):
                    raise Incomplete("uncertain CF recovery lacks the full original main context") from exc
                result = {"check": RESTORATION_CHECK, "result": "FAIL" if isinstance(exc, BehaviorFailure) else "INCOMPLETE",
                    "reason": "original bytes recovered independently; original input/readback qualification failed",
                    "recovered_original": recovered, "original_error": type(exc).__name__}
        else:
            fresh = self.navigation.reconnect("cf_original_unchanged", deadline_ns=time.monotonic_ns() + 60_000_000_000,
                                              expected_model=self.original)
            result = {"check": RESTORATION_CHECK, "result": "PASS", "scope": "fresh original full six-byte query; no mutation to compensate", "readback": fresh}
        self.data.update(protocol_restoration="verified", restore_result=result)
        self.save()
        return result

    def revalidate(self):
        for row in self.driver.observations:
            name = row.get("ui_xml_path")
            if not isinstance(name, str) or Path(name).name != name:
                raise Incomplete("sweep app source path changed")
            path = self.driver.directory / name
            raw = path.read_bytes()
            if path.is_symlink() or hashlib.sha256(raw).hexdigest() != row["ui_xml_sha256"]:
                raise Incomplete("sweep app original XML changed")
            snapshot = SimpleNamespace(raw_xml=raw, nodes=parse_ui(raw), foreground_activity=row["foreground_activity"])
            if not _same(read_fields(snapshot), row["fields"]):
                raise Incomplete("sweep app projection differs from original XML")
    def seal_final(self):
        """Resolve immutable epoch prefixes only after the source fully drains."""
        path = Path(self.runner.directory) / "jbv1/replay/behavior_replay_result.json"
        if self.runner.replay is not None or path.is_symlink() or not path.is_file():
            raise Incomplete("final sweep source is not a drained original artifact")
        raw = path.read_bytes()
        digest = hashlib.sha256(raw).hexdigest()
        if (self.proof.get("replay_sha256") != digest
                or self.data.get("source_finished", {}).get("replay_sha256", digest) != digest):
            raise Incomplete("final sweep artifact differs from the original finished-source hash")
        final = json.loads(raw)
        events = final["events"]
        stops = [index for index, row in enumerate(events) if row.get("state") == "stopping"]
        if (final.get("graceful_stop_confirmed") is not True or final.get("returncode") != 0
                or len(stops) != 1 or events[-1].get("state") != "stopped"
                or events[stops[0]].get("sessionTransportActive") is not True):
            raise Incomplete("final sweep evidence lacks one active pre-stop boundary and graceful completion")
        stop = stops[0]
        self.data["final_source"] = {"path": "jbv1/replay/behavior_replay_result.json",
            "sha256": digest, "event_count": len(events), "pre_stopping_end_index": stop}
        relevant = {"detector_command", "notification_requested", "notification_accepted", "session_transport"}
        for intent in self.data["intents"]:
            if all(key in intent for key in ("event_end_index", "closed_ns", "response_deadline_ns")):
                intent.setdefault("provisional_boundary", {"event_end_index": intent["event_end_index"],
                    "closed_ns": intent["closed_ns"], "response_deadline_ns": intent["response_deadline_ns"],
                    "result": deepcopy(intent.get("result"))})
            if intent.get("status") != "verified" or intent.get("result", {}).get("result") != "PASS":
                continue
            close = min(intent["closed_ns"], intent["response_deadline_ns"])
            indices = [index for index, row in enumerate(events[:stop]) if row.get("state") in relevant
                       and type(row.get("hostMonotonicNs")) is int and row["hostMonotonicNs"] <= close]
            if not indices:
                raise Incomplete("final sweep epoch has no actual complete source prefix")
            intent["sealed_event_end_index"] = max(indices) + 1
        # Clock selection cannot discard a late unowned write, transient state
        # change, or retirement without a producer timestamp anywhere before stop.
        if not _same(self._source_model(events[:stop]), self.original):
            raise Incomplete("complete final sweep history does not end in the original model")
        if len(self.data["intents"]) != 2:
            raise Incomplete("final CF qualification requires both original live ON and restoration transactions")
        target = {key: value for key, value in vars(_cf_selector()).items() if value is not None}
        checks = []
        for index, intent in enumerate(self.data["intents"]):
            if intent.get("status") != "verified" or intent.get("result", {}).get("result") != "PASS":
                intent["sealed_result"] = {"check": READ_CHECK if index == 0 else RESTORATION_CHECK,
                    "result": "FAIL" if intent.get("result", {}).get("result") == "FAIL" else "INCOMPLETE",
                    "reason": "the original live transaction was not verified; final evidence cannot promote it"}
                checks.append(intent["sealed_result"])
                continue
            args = dict(original_model=self.original, baseline_event_index=self.data["baseline"]["wire"]["baseline_event_index"],
                deadline_ns=intent["response_deadline_ns"], input_target=target, event_end_index=intent["sealed_event_end_index"],
                observed_until_ns=intent["closed_ns"])
            if index == 0:
                result = grade_cf_sweep_read(events, self.data["baseline"]["witness"], intent["action"],
                                             self.driver.observations, **args)
            else:
                result = grade_cf_restore(events, self.data["baseline"]["witness"],
                    self.data["intents"][0]["action"], intent["action"], self.driver.observations, **args)
            intent["sealed_result"] = result
            checks.append(result)
        self.data["qualification_evidence"] = "verified" if len(checks) == 2 and all(row["result"] == "PASS" for row in checks) else "unverified"
        self.save()
        return checks

    def _verify_delete_navigation(self, action):
        receipt = action.get("control_receipt") or {}
        if (action.get("input_method") != "semantic_long_click"
                or receipt.get("control_action") != "long_click" or receipt.get("action_id") != "32"
                or receipt.get("response_admitted") is not True or receipt.get("action_attempted") is not True
                or receipt.get("anchor_resource_id") != PACKAGE + ":id/tvName"
                or receipt.get("anchor_text") != OWNED_NAME or receipt.get("target_class") != "android.widget.TableRow"):
            raise Incomplete("owned Delete navigation has no admitted once-only native row long-click")
        sources = [row for row in self.driver.observations if row["source_id"] == action.get("source_id")]
        if (len(sources) != 1 or not _same(sources[0]["fields"].get("catalog"), self.data["owned_cache"]["catalog"])
                or action.get("raw_source", {}).get("sha256") != sources[0]["ui_xml_sha256"]):
            raise Incomplete("owned Delete navigation source changed its row timestamp, body ownership or catalog")

    def cleanup_cache(self):
        if self.data["protocol_restoration"] != "verified" or not self.data.get("source_finished"):
            raise Incomplete("cache recovery requires restored detector bytes and a stopped owned replay")
        if self.runner.replay is not None:
            raise Incomplete("cache deletion is supported only after the detector source is stopped")
        try:
            catalog = self.navigation.catalog("cache_cleanup_offline")
            rows = _catalog_rows(catalog)
            if _same(rows, self.data["original_catalog"]):
                if "owned_cache" in self.data and not self.data.get("delete_confirmation"):
                    raise Incomplete("owned cache disappeared without this run's deletion intent")
                self.data.update(cache_cleanup="verified", restoration="verified",
                    cache_result={"check": CACHE_CHECK, "result": "PASS", "scope": "fresh original catalog; no generated row remains", "catalog": catalog})
                self.navigation.cold_main("cache_original_main")
                self.save()
                return self.data["cache_result"]
            editor, catalog = self.navigation.editor(catalog, "cache_cleanup_offline")
            claim = _owned_cache(self.data["original_catalog"], catalog["fields"]["catalog"], editor["fields"]["sweep_editor"],
                self.original["sweepDefinitions"], previous=self.data.get("owned_cache"))
            if "owned_cache" not in self.data:
                claim.update(catalog_capture=catalog, editor_capture=editor)
                self.data["owned_cache"] = claim
                self.save()
            if self.data.get("delete_confirmation"):
                raise Incomplete("an earlier deletion is unresolved; its confirmation cannot be repeated")
            if self.data.get("delete_navigation"):
                raise Incomplete("an earlier Delete navigation is unresolved; its input cannot be repeated")
            navigation = {"status": "intent_recorded", "pending_ns": time.monotonic_ns(), "catalog": deepcopy(catalog)}
            self.data["delete_navigation"] = navigation
            self.save()
            count = len(self.driver.actions)
            try:
                action = self.driver.semantic_long_click("open_owned_sweep_delete", _selector("tvName", text=OWNED_NAME,
                    class_name="android.widget.TextView"), clickable_ancestor=True)
            except BaseException as exc:
                navigation["error"] = type(exc).__name__
                if len(self.driver.actions) <= count:
                    self.save()
                    raise
                action = self.driver.actions[count]
            navigation.update(action=deepcopy(action), status="attempted")
            self.save()
            self._verify_delete_navigation(action)
            dialog = self.navigation.wait({"screen": "delete_sweep_confirmation"}, "owned_sweep_delete_dialog",
                start_ns=action["host_bounds_ns"][1], deadline_ns=time.monotonic_ns() + 30_000_000_000)
            if dialog["fields"]["delete_confirmation"]["name"] != OWNED_NAME:
                raise Incomplete("Delete dialog does not name this run's owned generated row")
            confirmation = {"status": "intent_recorded", "pending_ns": time.monotonic_ns(), "dialog": deepcopy(dialog)}
            self.data["delete_confirmation"] = confirmation
            self.save()
            count = len(self.driver.actions)
            context = (_selector("tvPrompt", text="Delete " + OWNED_NAME + "?"),
                       _selector("btOK", text="OK", clickable=True),
                       _selector("btCancel", text="CANCEL", clickable=True))
            confirmation["context"] = [{key: value for key, value in vars(item).items() if value is not None} for item in context]
            self.save()
            try:
                action = self.driver.semantic_click("confirm_owned_sweep_delete", _selector("btOK", text="OK", clickable=True), context=context)
                confirmation["action"] = deepcopy(action)
            except BaseException as exc:
                confirmation["error"] = type(exc).__name__
                if len(self.driver.actions) > count:
                    confirmation["action"] = deepcopy(self.driver.actions[count])
                else:
                    confirmation["status"] = "not_dispatched"
                    self.save()
                    raise
                self.save()
            confirmation["status"] = "attempted"
            self.save()
            returned = self.navigation.wait({"screen": "sweeps_catalog"}, "owned_sweep_delete_returned",
                start_ns=confirmation["pending_ns"], deadline_ns=time.monotonic_ns() + 30_000_000_000)
            if not _same(returned["fields"]["catalog"], self.data["original_catalog"]):
                raise Incomplete("owned Delete did not leave the complete original catalog; input is not repeated")
            persisted = self.navigation.catalog("cache_delete_persistent")
            if not _same(persisted["fields"]["catalog"], self.data["original_catalog"]):
                raise Incomplete("original sweep catalog did not persist across a cold restart")
            self.navigation.cold_main("sweep_cache_restored_main")
            self.data.update(cache_cleanup="verified", restoration="verified", cache_result={"check": CACHE_CHECK,
                "result": "PASS", "scope": "only owned generated row removed; original observed rows and timestamps persist",
                "catalog": persisted, "evidence": RECOVERY_FILE})
            self.save()
            return self.data["cache_result"]
        except BaseException as exc:
            self.data.update(cache_cleanup="unverified", restoration="unverified", cache_error=type(exc).__name__)
            self.save()
            raise


def restore_sweeps(runner):
    """Recover the admitted live owner; no detector factory seed is inferred."""
    path = Path(runner.directory) / RECOVERY_FILE
    if not path.exists():
        return "not_needed"
    owner = getattr(runner, "_jbv1_sweeps_owner", None)
    if owner is None:
        raise Incomplete("sweep recovery requires its admitted owner; automatic crash resumption is not selected")
    if runner.replay is not None:
        owner.restore_live()
    else:
        owner.cleanup_cache()
    return owner.data["restoration"]


def run_sweeps(runner):
    """Run one controlled CF read and recover both protocol and generated cache."""
    from behavior_capture import ReplaySession, jbv1_programming_scenario

    if runner.journal is None:
        raise Incomplete("sweep recipe requires the existing admitted DUT recovery owner")
    baseline = runner.journal.value["baseline"]
    if (baseline["device"].get("proxy_ble") is not True or baseline["obd"].get("enabled") is not False
            or baseline["slots"].get("enabled") is not False):
        raise Incomplete("sweep recipe requires saved proxy mode with OBD and AutoPush disabled")
    backend = getattr(runner.args, "android_observation", "observer")
    digest = getattr(runner.args, "android_observer_apk_sha256", None)
    device = AndroidDevice.select(runner.args.android_serial, adb=runner.args.adb or "adb",
                                  observation_backend=backend, observer_apk_sha256=digest)
    info, app = device.info(), device.package_info(PACKAGE)
    if (app.version_name, app.version_code) != SELECTED_APP_BUILD.get():
        raise Incomplete("sweep recipe has no qualified adapter for this app version")
    _prepare_awake(runner, device, info, backend=backend, observer_sha256=digest)
    device.launch(PACKAGE)
    initial = device.snapshot()
    if not _disconnected_main(initial):
        raise Incomplete("sweep recipe requires the original disconnected Main screen")
    directory = Path(runner.directory) / "jbv1"
    directory.mkdir(mode=0o700, exist_ok=False)
    atomic_json(Path(runner.directory) / APP_RECOVERY_FILE, {"schema": 1, "identity": _identity(runner.expected),
        "package": PACKAGE, "serial": info.serial, "adb": device.adb, "version_name": app.version_name,
        "version_code": app.version_code, "boot_id": info.boot_id, "observation_backend": backend,
        "observer_apk_sha256": digest, "baseline": {"connected": False, "foreground_activity": initial.foreground_activity},
        "settings_intents": [], "app_mute_intents": [], "restoration": "required", "stage": "backed_up"})
    proof = {"schema": 1, "scope": SCOPE, "identity": _identity(runner.expected), "checks": [],
             "app_lifecycle": [], "collection_completed": False}
    driver = Jbv1Driver(device, directory / "android", session_id="sweeps-" + str(time.monotonic_ns()),
                        package=PACKAGE, read_fields=read_fields)
    driver._record(initial, "original_disconnected_main")
    navigation = _Navigation(runner, driver, proof, directory / "sweeps.json")
    navigation.save()
    runner.plan["jbv1"] = {"proof_file": "jbv1/sweeps.json", "scope": SCOPE}
    atomic_json(Path(runner.directory) / "observations.json", runner.plan)
    owner, normal, failure, read_result = None, None, None, None
    try:
        catalog = navigation.catalog("original_sweep_catalog", cold=False)
        _catalog_baseline(catalog["fields"]["catalog"])
        navigation.cold_main("after_original_sweep_catalog")
        normal = runner.mode("normal")
        proof["normal_before"] = normal
        replay = ReplaySession(Path(__file__).resolve().parents[2] / "tools/v1replay/.build/v1replay",
            directory / "replay", "jbv1-programming", authored=jbv1_programming_scenario())
        runner.replay = replay
        replay.start()
        proof["initial_idle"] = replay.release_after_idle(3, pump=runner.pump)
        proof["source_complete"] = replay.wait_complete(timeout_s=10, pump=runner.pump)
        adverts = [row for row in replay.events if row.get("state") == "advertising_state"]
        hidden = adverts[-1] if adverts else {}
        if not (hidden.get("hiddenAfterSubscribe") is True and hidden.get("hideAfterSubscribeConfigured") is True
                and hidden.get("displaySubscribed") is True and hidden.get("advertising") is False):
            raise Incomplete("sweep upstream source was not isolated before app connection")
        commands = [(i, row) for i, row in enumerate(replay.events) if row.get("state") == "detector_command"]
        if not commands or type(commands[-1][1].get("transportGeneration")) is not int:
            raise Incomplete("sweep source lacks its original upstream owner")
        proof.update(upstream_anchor_index=commands[-1][0], upstream_anchor=deepcopy(commands[-1][1]),
                     detector_before_phone=_latest(replay.events), hidden_upstream=hidden)
        deadline = time.monotonic_ns() + 60_000_000_000
        index = navigation.connect("sweep_initial", deadline_ns=deadline)
        original = navigation.baseline("sweep_original", after_event_index=index, deadline_ns=deadline,
                                       expected_model=proof["detector_before_phone"])
        if original["wire"]["transport_generation"] != commands[-1][1]["transportGeneration"]:
            raise Incomplete("sweep app admission replaced the original upstream owner")
        binding = {"identity": _identity(runner.expected), "serial": info.serial, "boot_id": info.boot_id,
                   "version_name": app.version_name, "version_code": app.version_code,
                   "observer_apk_sha256": original["witness"]["observer_apk_sha256"]}
        owner = _Owner(runner, navigation, original, catalog, binding)
        runner._jbv1_sweeps_owner = owner
        owner.current()
        proof["checks"].append({"check": SNAPSHOT_CHECK, "result": "PASS", "scope": "original six bytes, sweeps, main context and complete pre-input app catalog", "evidence": RECOVERY_FILE})
        read_result = owner.read()
        proof["checks"].append(read_result)
    except BaseException as exc:
        failure = exc
        proof["error"] = type(exc).__name__
        if not any(row.get("check") == READ_CHECK for row in proof["checks"]):
            proof["checks"].append({"check": READ_CHECK, "result": "FAIL" if isinstance(exc, BehaviorFailure) else "INCOMPLETE", "reason": str(exc)})
    finally:
        if owner is not None:
            # Catalog ownership and protocol compensation are independent: a
            # failed body read must never prevent restoring the detector bytes.
            try:
                owner.capture_cache()
            except BaseException as exc:
                proof["cache_capture_error"] = type(exc).__name__
                failure = failure or exc
            try:
                proof["checks"].append(owner.restore_live())
            except BaseException as exc:
                owner.data.update(protocol_restoration="unverified", restoration="unverified")
                owner.save()
                proof["checks"].append({"check": RESTORATION_CHECK, "result": "FAIL" if isinstance(exc, BehaviorFailure) else "INCOMPLETE", "reason": str(exc)})
                failure = failure or exc
            try:
                owner.revalidate()
            except BaseException as exc:
                proof["source_revalidation_error"] = type(exc).__name__
                failure = failure or exc
                proof["checks"][:] = [row for row in proof["checks"] if row.get("check") != READ_CHECK]
                proof["checks"].append({"check": READ_CHECK, "result": "FAIL" if isinstance(exc, BehaviorFailure) else "INCOMPLETE", "reason": str(exc)})
        replay = runner.replay
        if replay is not None:
            try:
                result = replay.finish(bool(read_result and owner and owner.data["protocol_restoration"] == "verified"))
                if result.get("graceful_stop_confirmed") is True:
                    runner.replay = None
                raw = (directory / "replay" / "behavior_replay_result.json").read_bytes()
                proof["replay_sha256"] = hashlib.sha256(raw).hexdigest()
                disk = json.loads((directory / "replay" / "detector-state.json").read_text())
                if (owner is None or not _same(disk, owner.original) or result.get("lifecycle_completed") is not True):
                    raise Incomplete("sweep lifecycle or flushed original detector model is incomplete")
                owner.data["source_finished"] = {"graceful": True, "replay_sha256": proof["replay_sha256"]}
                owner.save()
                proof["checks"].append({"check": LIFECYCLE_CHECK, "result": "PASS", "scope": "finite clear source completed; graceful stop flushed the full original detector model"})
            except BaseException as exc:
                proof["checks"].append({"check": LIFECYCLE_CHECK, "result": "INCOMPLETE", "reason": str(exc)})
                failure = failure or exc
                # Safe cleanup after a failed qualification still needs a
                # graceful stop and the independently restored original model.
                if owner is not None and replay.result and replay.result.get("graceful_stop_confirmed") is True:
                    disk_path = directory / "replay" / "detector-state.json"
                    if disk_path.is_file() and _same(json.loads(disk_path.read_text()), owner.original):
                        owner.data["source_finished"] = {"graceful": True, "qualification_complete": False}
                        owner.save()
        if owner is not None:
            if owner.data.get("source_finished"):
                sealed = None
                try:
                    sealed = owner.seal_final()
                    for check in sealed:
                        previous = [row for row in proof["checks"] if row.get("check") == check["check"]]
                        if any(row.get("result") != "PASS" for row in previous):
                            continue
                        proof["checks"][:] = [row for row in proof["checks"] if row.get("check") != check["check"]]
                        proof["checks"].append(check)
                    for check in sealed:
                        _require_pass(check)
                except BaseException as exc:
                    owner.data["qualification_evidence"] = "unverified"
                    owner.save()
                    proof["source_sealing_error"] = type(exc).__name__
                    failure = failure or exc
                    if sealed is None and not any(row.get("result") != "PASS" and row.get("check") == READ_CHECK for row in proof["checks"]):
                        proof["checks"][:] = [row for row in proof["checks"] if row.get("check") != READ_CHECK]
                        proof["checks"].append({"check": READ_CHECK, "result": "FAIL" if isinstance(exc, BehaviorFailure) else "INCOMPLETE", "reason": str(exc)})
            try:
                proof["checks"].append(owner.cleanup_cache())
            except BaseException as exc:
                proof["checks"].append({"check": CACHE_CHECK, "result": "FAIL" if isinstance(exc, BehaviorFailure) else "INCOMPLETE", "reason": str(exc)})
                failure = failure or exc
        if normal is not None:
            try:
                current = runner.status()
                if any(current.get(key) != normal.get(key) for key in ("git", "image", "boot", "mode", "slot", "persist", "enabled")):
                    raise Incomplete("sweep DUT identity or configuration changed before target admission")
                runner.observe_replay_target()
            except BaseException as exc:
                failure = failure or exc
        proof["collection_completed"] = failure is None
        navigation.save()
        runner.checks.extend(proof["checks"])
    if failure is not None:
        raise failure
    return []
