"""Scoped generated-profile UI reader and in-place preservation policy.

This candidate uses the existing bench's Android evidence and once-only controls.
It does not rename/delete profiles or claim app-database timestamp restoration.
"""
from __future__ import annotations

from jbv1_profile_options import (LASER, CHECKED_CONTEXT_OPTIONS, IMF_OFF_OPTIONS, REVEAL_OPTIONS,
    ProfileChoiceOption, native_target, other_values, valid_value, require_option)

import re
from copy import deepcopy

from android import AndroidObservationError, Selector, parse_ui
from behavior_state import Incomplete

PACKAGE = "com.johnboysoftware.jbv1"
GENERATED_KEY = "Unknown.G2"
GENERATED_NAME = "Unknown"
EDITOR_ACTIVITY = PACKAGE + "/.V1SettingsActivity"
CATALOG_ACTIVITY = PACKAGE + "/.V1SettingsListActivity"


# The source reconstructs the full payload from these actual checked widgets.
# A missing/offscreen widget is never replaced with an expected setting.
BIT_CONTROLS = {
    "cbXBand": (0, 0, False), "cbKBand": (0, 1, False),
    "cbKaBand": (0, 2, False), "cbLaser": (0, 3, False),
    "rbMvZero": (0, 4, True), "cbMemoLoud": (0, 5, False),
    "cbXKMuteRear": (0, 6, True), "cbKuBand": (0, 7, True),
    "rbUSA": (1, 0, False), "cbKVerifier": (1, 1, False),
    "cbRearLaser": (1, 2, False), "cbCustomFrequencies": (1, 3, True),
    "cbKaPriority": (1, 4, True), "cbFastLaserDetection": (1, 5, False),
    "cbStartupSequence": (2, 0, False), "cbRestingDisplay": (2, 1, False),
    "cbBsmPlus": (2, 2, True), "cbMRCT": (2, 7, True),
    "cbDriveSafe3D": (3, 2, True), "cbDriveSafe3DHD": (3, 3, True),
    "cbRedflexHalo": (3, 4, True), "cbRedflexNK7": (3, 5, True),
    "cbEkin": (3, 6, True), "cbPhotoVerifier": (3, 7, True),
    "cbGatsoRT4": (4, 0, True), "cbIntersectionMgmtFilter": (4, 1, True),
}
RADIO_GROUPS = {
    "version": ("rbV3", "rbV4"), "region": ("rbUSA", "rbEuro"),
    "mode": ("rbAllBogeys", "rbLogic", "rbAdvLogic"),
    "muted_volume": ("rbMvLever", "rbMvZero"),
    "ka_sensitivity": ("rbKaSensFull", "rbKaSensOriginal", "rbKaSensRelaxed"),
    "k_sensitivity": ("rbKSensFull", "rbKSensOriginal", "rbKSensRelaxed"),
    "x_sensitivity": ("rbXSensFull", "rbXSensOriginal", "rbXSensRelaxed"),
    "auto_mute": ("rbAutoMuteOff", "rbAutoMuteOn", "rbAutoMuteAdvanced"),
}
CONTROL_IDS = tuple(dict.fromkeys((*BIT_CONTROLS, *(item for group in RADIO_GROUPS.values() for item in group))))


def _nodes(snapshot, activity):
    if snapshot.foreground_activity != activity:
        raise Incomplete("profile capture is outside the selected activity")
    nodes = parse_ui(snapshot.raw_xml)
    if any(node.attributes.get("observation-role") for node in nodes):
        raise Incomplete("profile reader requires the actual full hierarchy")
    return nodes


def _one(nodes, suffix, *, visible=None):
    found = [node for node in nodes if node.package == PACKAGE
             and node.resource_id == PACKAGE + ":id/" + suffix
             and (visible is None or node.visible is visible)]
    if len(found) != 1:
        raise Incomplete("profile control is missing or ambiguous: " + suffix)
    return found[0]


def _descendants(nodes, parent):
    found = []
    for index, node in enumerate(nodes):
        cursor = node.parent_index
        for _ in range(128):
            if cursor is None:
                break
            if type(cursor) is not int or not 0 <= cursor < index:
                raise Incomplete("profile hierarchy ancestry is invalid")
            if cursor == parent:
                found.append(node)
                break
            cursor = nodes[cursor].parent_index
        else:
            raise Incomplete("profile hierarchy ancestry exceeds its bound")
    return found


def read_profile_catalog(snapshot):
    nodes = _nodes(snapshot, CATALOG_ACTIVITY)
    table = _one(nodes, "v1SettingsListTable", visible=True)
    table_index = nodes.index(table)
    rows = [(index, node) for index, node in enumerate(nodes) if node.parent_index == table_index]
    values, headers = [], 0
    if not rows:
        raise Incomplete("profile catalog has no complete rows")
    for row_index, row in rows:
        if row.class_name != "android.widget.TableRow" or not row.visible:
            raise Incomplete("profile catalog row is not completely observed")
        members = _descendants(nodes, row_index)
        item = {key: _one(members, suffix, visible=True).text for suffix, key in
                (("tvName", "name"), ("tvUpdated", "updated"), ("tvPushed", "pushed"))}
        if item == {"name": "Name", "updated": "Updated", "pushed": "Pushed"}:
            headers += 1
            if row.clickable or row.long_clickable:
                raise Incomplete("profile catalog header unexpectedly authorizes input")
            continue
        if (not item["name"] or not row.enabled or not row.clickable or not row.long_clickable
                or not re.fullmatch(r"\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}", item["updated"])
                or (item["pushed"] and not re.fullmatch(r"\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}", item["pushed"]))):
            raise Incomplete("profile catalog row lacks complete name, metadata or actions")
        values.append(item)
    if headers != 1 or len({item["name"] for item in values}) != len(values):
        raise Incomplete("profile catalog headers or names are ambiguous")
    return values


def read_profile_editor(snapshot, *, option=LASER, association_peek=False):
    """Read captured checked state, including raw offscreen logical widgets.

    Offscreen values can describe the editor's complete logical payload. They
    never authorize input; the target checkbox and Save each require visibility.
    """
    option = require_option(option)
    if type(association_peek) is not bool:
        raise ValueError("association projection must be explicitly typed")
    nodes = _nodes(snapshot, EDITOR_ACTIVITY)
    name = _one(nodes, "etName", visible=True)
    save = _one(nodes, "btSave", visible=True)
    if (name.class_name != "android.widget.EditText" or not name.text or len(name.text) > 128
            or save.class_name != "android.widget.Button" or save.text != "SAVE"
            or not save.enabled or not save.clickable or 16 not in save.action_ids):
        raise Incomplete("profile editor name or explicit Save is incomplete")
    checked, visible = {}, {}
    for control in CONTROL_IDS:
        node = _one(nodes, control)
        if (not node.checkable or node.attributes.get("checked") not in {"true", "false"}
                or node.class_name not in {"android.widget.CheckBox", "android.widget.RadioButton"}):
            raise Incomplete("profile editor has a partial checked widget: " + control)
        checked[control], visible[control] = node.checked, node.visible
    selected = {}
    for group, controls in RADIO_GROUPS.items():
        matches = [control for control in controls if checked[control]]
        if len(matches) != 1:
            raise Incomplete("profile editor radio group is missing or ambiguous: " + group)
        selected[group] = matches[0]
    if selected["version"] != "rbV4" or selected["region"] != "rbUSA":
        raise Incomplete("profile editor fixture requires actual Gen2 and USA selections")
    payload = [0, 0, 0, 0, 252, 255]
    for control, (byte, bit, inverse) in BIT_CONTROLS.items():
        payload[byte] |= int(checked[control] is not inverse) << bit
    for group, byte, shift, mapping in (
        ("ka_sensitivity", 1, 6, (3, 2, 1)),
        ("k_sensitivity", 2, 5, (2, 3, 1)),
        ("x_sensitivity", 3, 0, (2, 3, 1)),
        ("auto_mute", 2, 3, (3, 2, 1)),
    ):
        payload[byte] |= mapping[RADIO_GROUPS[group].index(selected[group])] << shift
    spinner = [node for node in nodes if node.package == PACKAGE
               and node.resource_id == PACKAGE + ":id/spSweepSet"]
    association = None
    if spinner:
        if len(spinner) != 1 or not spinner[0].visible:
            raise Incomplete("profile sweep association is ambiguous or hidden")
        labels = [node for node in _descendants(nodes, nodes.index(spinner[0]))
                  if node.package == PACKAGE and node.visible and node.class_name == "android.widget.TextView"]
        if len(labels) != 1 or not labels[0].text:
            raise Incomplete("profile sweep association has no actual selected label")
        association = labels[0].text
    if option in IMF_OFF_OPTIONS:
        imf = _one(nodes, "cbIntersectionMgmtFilter", visible=True)
        if checked["cbIntersectionMgmtFilter"] is not False or imf.text != "Intersection Mgmt Filter":
            raise Incomplete(option.label + " requires its actual visible IMF-off precondition")
    logical_peek = association_peek and checked["cbCustomFrequencies"] is True
    if logical_peek and (name.text != GENERATED_NAME or association != "Current"):
        raise Incomplete("logical association peek requires the actual generated Current sweep panel")
    value = option.value(payload)
    control, caption, native_class, _ = native_target(option, value)
    target = _one(nodes, control)
    if target.attributes.get("visible-to-user") not in {"true", "false"}:
        raise Incomplete("profile logical target has no actual visibility state")
    if (not target.enabled or not target.clickable or 16 not in target.action_ids
            or (option is not LASER and target.text != caption)
            or type(option) is ProfileChoiceOption and target.class_name != native_class):
        raise Incomplete("selected profile logical control has invalid caption or capability metadata")
    if option in CHECKED_CONTEXT_OPTIONS and (target.class_name != "android.widget.CheckBox" or target.text != ""):
        raise Incomplete(option.label + " requires its actual blank native CheckBox")
    fields = {"screen": "programming", "profile_editor": True, "name": name.text,
            "laser_enabled": checked["cbLaser"], "ka_enabled": checked["cbKaBand"], "user_bytes": payload,
            "profile_mode": RADIO_GROUPS["mode"].index(selected["mode"]) + 1,
            "sweep_association": association, "checked": checked,
            "visible_controls": visible, "full_byte_app_database_restoration": False}
    fields[option.field] = value
    return fields


def complete_association(before, revealed, restored):
    """Join an explicit, unsaved CF panel reveal and reverted editor read."""
    def body(value):
        return {key: value[key] for key in ("name", "checked", "profile_mode")}
    if (before["name"] != GENERATED_NAME or not _exact(body(before), body(restored))
            or before["checked"]["cbCustomFrequencies"] is not False
            or revealed["checked"]["cbCustomFrequencies"] is not True
            or not revealed.get("sweep_association")):
        raise Incomplete("profile association reveal was not restored to its original logical body")
    expected = deepcopy(before["checked"])
    expected["cbCustomFrequencies"] = True
    if not _exact(revealed["checked"], expected) or revealed["name"] != before["name"] or not _exact(revealed["profile_mode"], before["profile_mode"]):
        raise Incomplete("profile association reveal changed another editor value")
    result = deepcopy(restored)
    result["sweep_association"] = revealed["sweep_association"]
    result["association_source"] = "actual unsaved CF reveal and restored logical body"
    return result


def admit_profile_baseline(catalog, editor, original_model):
    owned = [row for row in catalog if row["name"] == GENERATED_KEY]
    expected_mode = {119: 1, 24: 2, 56: 3}.get(original_model.get("mode"))
    if (len(owned) != 1 or editor["name"] != GENERATED_NAME
            or original_model.get("v1Version") != "4.1038"
            or not _exact(editor["user_bytes"], original_model.get("userBytes"))
            or editor["profile_mode"] != expected_mode
            or editor["checked"]["cbCustomFrequencies"] is not False
            or not editor.get("sweep_association")):
        raise Incomplete("profile catalog/editor is not the complete original generated fixture")
    return {"catalog": deepcopy(catalog), "body": {key: deepcopy(editor[key]) for key in
            ("name", "user_bytes", "profile_mode", "sweep_association")},
            "named_rows": deepcopy([row for row in catalog if row["name"] != GENERATED_KEY]),
            "generated_metadata_may_change": True,
            "unrestored_usage_metadata": ["generated updated/pushed timestamps", "pushedProfile selection cache"],
            "full_byte_app_database_restoration": False}


def verify_profile_return(baseline, catalog, editor):
    named = [row for row in catalog if row["name"] != GENERATED_KEY]
    body = {key: editor[key] for key in ("name", "user_bytes", "profile_mode", "sweep_association")}
    generated = [row for row in catalog if row["name"] == GENERATED_KEY]
    if not _exact(named, baseline["named_rows"]) or len(generated) != 1 or not _exact(body, baseline["body"]):
        raise Incomplete("profile restoration changed a named row or did not restore the exact generated logical body")
    old = next(row for row in baseline["catalog"] if row["name"] == GENERATED_KEY)
    return {"status": "PASS", "generated_metadata_before": old,
            "generated_metadata_after": deepcopy(generated[0]),
            "generated_metadata_changed": old != generated[0],
            "unrestored_usage_metadata": deepcopy(baseline["unrestored_usage_metadata"]),
            "full_byte_app_database_restoration": False}


def admit_sorter_inventory(catalog, entries, original_model, *, after_catalog, option=LASER):
    """Prove profile sort/cache priority cannot break a current-catalog tie.

    Mode is deliberately ignored because the matcher has a mode-free pass.
    Clearing K conservatively covers its Euro-only K-bit comparison exception.
    At most one Gen1 entry is supported, so it has no Gen1 tie either.
    """
    option = require_option(option)
    if not _exact(catalog, after_catalog):
        raise Incomplete("read-only profile inventory changed the catalog")
    names = [row["name"] for row in catalog if row["name"].endswith(".G2")]
    if len(catalog) - len(names) > 1 or GENERATED_KEY not in names:
        raise Incomplete("profile sorter proof requires the generated Gen2 entry and at most one Gen1 entry")
    if (not isinstance(entries, list) or len(entries) != len(names)
            or [entry.get("catalog_name") for entry in entries] != names):
        raise Incomplete("profile sorter inventory is partial, duplicated or reordered")
    normalized, bodies = [], {}
    for entry in entries:
        fields = entry.get("witness", {}).get("fields", {})
        values = fields.get("user_bytes")
        if (fields.get("name") != entry["catalog_name"][:-3] or fields.get("profile_editor") is not True
                or fields.get("screen") != "programming" or type(values) is not list or len(values) != 6
                or any(type(value) is not int or not 0 <= value <= 255 for value in values)):
            raise Incomplete("profile sorter body lacks its complete actual editor identity and bytes")
        key = (values[0] & ~2, *values[1:])
        if key in normalized:
            raise Incomplete("profile bodies can tie under the actual mode-free/Euro matcher")
        normalized.append(key)
        bodies[entry["catalog_name"]] = {key: deepcopy(fields[key]) for key in
            ("name", "user_bytes", "profile_mode", "sweep_association", "checked")}
    if not _exact(bodies[GENERATED_KEY]["user_bytes"], original_model.get("userBytes")):
        raise Incomplete("generated profile inventory does not contain the independently saved original bytes")
    original_bytes = bodies[GENERATED_KEY]["user_bytes"]
    targets = [option.target(original_bytes, value) for value in other_values(option, option.value(original_bytes))]
    target_keys = [(target[0] & ~2, *target[1:]) for target in targets]
    if any((body["user_bytes"][0] & ~2, *body["user_bytes"][1:]) in target_keys
           for name, body in bodies.items() if name != GENERATED_KEY):
        raise Incomplete("the selected option target would create a matcher tie with a named profile")
    return {"catalog": deepcopy(catalog), "entries": deepcopy(entries), "bodies": bodies,
            "option": option.record(),
            "normalized_keys": [list(key) for key in normalized],
            **({"target_normalized_keys": [list(key) for key in target_keys]} if type(option) is ProfileChoiceOption
               else {"target_normalized_key": list(target_keys[0])}),
            "selection_effect": "none for the unchanged captured catalog; all possible matcher ties excluded",
            "pushed_profile_value_restored": False,
            "scope": "all current Gen2 bodies pairwise distinct even with K bit ignored; at most one current Gen1 row"}


def verify_sorter_inventory(original, current):
    named = [row for row in current["catalog"] if row["name"] != GENERATED_KEY]
    old_named = [row for row in original["catalog"] if row["name"] != GENERATED_KEY]
    if not _exact(named, old_named) or not _exact(current["bodies"], original["bodies"]):
        raise Incomplete("profile sorter/body preservation changed a named row or captured logical body")
    return {"result": "PASS", "selection_effect": current["selection_effect"],
            "pushed_profile_value_restored": False, "full_byte_app_database_restoration": False}


def _exact(left, right):
    return type(left) is type(right) and (left.keys() == right.keys() and all(
        _exact(left[key], right[key]) for key in left) if isinstance(left, dict) else
        len(left) == len(right) and all(_exact(a, b) for a, b in zip(left, right)) if isinstance(left, list) else left == right)



class ProfileNavigation:
    """Small UI route for the existing driver; no source/replay ownership."""
    def __init__(self, driver, *, option=LASER):
        self.driver = driver
        self.option = require_option(option)

    def open_generated(self):
        return self.open_profile(GENERATED_KEY)

    def open_profile(self, key):
        if not isinstance(key, str) or not key.endswith(".G2") or not key[:-3]:
            raise Incomplete("profile inventory needs its exact observed Gen2 key")
        return self.driver.semantic_click("open_profile_editor",
            Selector(package=PACKAGE, resource_id=PACKAGE + ":id/tvName", text=key, visible=True),
            clickable_ancestor=True)

    def stage_laser(self, original):
        if self.option is not LASER:
            raise Incomplete("stage_laser is reserved for the default Laser route")
        return self.stage_option(original)

    def stage_option(self, original, *, target_value=None):
        if not valid_value(self.option, original):
            raise Incomplete("profile input requires its actual canonical original value")
        if type(self.option) is ProfileChoiceOption:
            if not valid_value(self.option, target_value) or target_value == original:
                raise Incomplete("profile radio input requires a different canonical target")
            control, caption, native_class, _ = native_target(self.option, target_value)
            return self.driver.semantic_click("stage_profile_" + self.option.key,
                Selector(package=PACKAGE, resource_id=PACKAGE+":id/"+control, text=caption,
                         class_name=native_class, checked=False, enabled=True, visible=True),
                expected_checked=False, checkable_target=True, value=target_value)
        target = {"class_name": "android.widget.CheckBox", "checked": original, "enabled": True} if self.option in CHECKED_CONTEXT_OPTIONS else {}
        return self.driver.semantic_click("stage_profile_" + self.option.key,
            Selector(package=PACKAGE, resource_id=PACKAGE + ":id/" + self.option.control, text=self.option.caption, visible=True, **target),
            expected_checked=original, checkable_target=True, value=not original)

    def ensure_visible(self, editor, original, *, target_value=None):
        """Reveal only the selected generated option, without changing its state."""
        choice = type(self.option) is ProfileChoiceOption
        if self.option not in REVEAL_OPTIONS and not choice:
            return None
        if choice and (not valid_value(self.option, target_value) or target_value == original):
            raise Incomplete("profile radio reveal requires a different canonical target")
        control, caption, native_class, before_checked = native_target(self.option, target_value if choice else original)
        if choice:
            before_checked = False
        visible = editor.get("visible_controls", {}).get(control)
        if (editor.get("name") != GENERATED_NAME or not valid_value(self.option, original)
                or not _exact(editor.get(self.option.field), original) or type(visible) is not bool):
            raise Incomplete("selected reveal lacks its actual generated editor state")
        if visible:
            return None
        device = self.driver.device
        snapshot = device.snapshot
        reads = 0

        def guarded_snapshot(*args, **kwargs):
            nonlocal reads
            ui = snapshot(*args, **kwargs)
            try:
                actual = read_profile_editor(ui, option=self.option)
                if any(not _exact(actual[key], editor[key]) for key in
                       ("name", "user_bytes", "profile_mode", "checked")):
                    raise Incomplete("option reveal refuses a changed or named profile body")
            except Incomplete as exc:
                if reads:
                    raise AndroidObservationError("profile_reveal_body_changed", raw_xml=ui.raw_xml,
                        raw_observer_response="", receipt={"host_start_ns": ui.host_start_ns,
                            "host_end_ns": ui.host_end_ns, "ui_admitted": False}) from exc
                raise
            reads += 1
            return ui

        device.snapshot = guarded_snapshot
        try:
            action = self.driver.semantic_show_on_screen("reveal_profile_" + self.option.key,
                Selector(package=PACKAGE, resource_id=PACKAGE + ":id/" + control,
                         class_name=native_class, text=caption, checked=before_checked, enabled=True, visible=False),
                scroll_ancestor=Selector(package=PACKAGE, resource_id=PACKAGE + ":id/sv",
                                         class_name="android.widget.ScrollView", enabled=True, visible=True))
        finally:
            device.snapshot = snapshot
        if reads != 2:
            raise Incomplete("option reveal lacks its actual before and after SDK snapshots")
        receipt = action.get("control_receipt", {})
        if any(receipt.get(key) is not True for key in
               ("response_admitted", "action_attempted", "accepted", "show_readback_verified")):
            raise Incomplete("selected option reveal has no admitted visible unchanged-state readback")
        return action

    def save(self, editor):
        if (editor.get("name") != GENERATED_NAME or not valid_value(self.option, editor.get(self.option.field))
                or type(editor.get("profile_mode")) is not int or editor.get("profile_mode") not in (1, 2, 3)):
            raise Incomplete("Save requires the actual selected generated editor state")
        if self.option in IMF_OFF_OPTIONS and editor.get("checked", {}).get("cbIntersectionMgmtFilter") is not False:
            raise Incomplete(self.option.label + " Save requires its actual IMF-off precondition")
        value = editor[self.option.field]
        control, caption, native_class, checked = native_target(self.option, value)
        mode_id, mode_text = (("rbAllBogeys", "All-Bogeys"), ("rbLogic", "Logic"),
                              ("rbAdvLogic", "Adv Logic"))[editor["profile_mode"] - 1]
        checked_target = {"class_name": "android.widget.CheckBox", "enabled": True} if self.option in CHECKED_CONTEXT_OPTIONS else {}
        if type(self.option) is ProfileChoiceOption:
            checked_target = {"class_name": native_class, "enabled": True}
        context = (
            Selector(package=PACKAGE, resource_id=PACKAGE + ":id/etName", text=GENERATED_NAME, visible=True),
            Selector(package=PACKAGE, resource_id=PACKAGE + ":id/" + control,
                     text=caption, checked=checked, visible=True, **checked_target),
            Selector(package=PACKAGE, resource_id=PACKAGE + ":id/rbV4", text="Gen2 (v4.1)", checked=True, visible=True),
            Selector(package=PACKAGE, resource_id=PACKAGE + ":id/rbUSA", text="USA", checked=True, visible=True),
            Selector(package=PACKAGE, resource_id=PACKAGE + ":id/" + mode_id, text=mode_text, checked=True, visible=True),
        )
        if self.option in IMF_OFF_OPTIONS:
            context += (Selector(package=PACKAGE, resource_id=PACKAGE + ":id/cbIntersectionMgmtFilter",
                                 text="Intersection Mgmt Filter", checked=False, visible=True),)
        mode = {"context_mode": "checked_context"} if self.option in CHECKED_CONTEXT_OPTIONS else {}
        return self.driver.semantic_click("save_generated_profile",
            Selector(package=PACKAGE, resource_id=PACKAGE + ":id/btSave", text="SAVE",
                     class_name="android.widget.Button", visible=True), value=value, context=context, **mode)
