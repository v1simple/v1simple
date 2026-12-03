"""Profile Save proof using the shared native and packet-evidence joins.

The caller owns navigation, cold process proof, XML reprojection and restoration.
This scoped route permits one unchanged-mode request, but no sweep write.
"""
from __future__ import annotations

import base64
import binascii
import json
import re
from copy import deepcopy

from behavior_state import Incomplete
from jbv1 import PACKAGE, _admit, _bounds, grade_state
from jbv1_controls import _command_valid
from jbv1_profile_editor import GENERATED_NAME, complete_association
from jbv1_profile_options import (LASER, CHECKED_CONTEXT_OPTIONS, IMF_OFF_OPTIONS,
    ProfileChoiceOption, native_target, valid_value, require_option)
from jbv1_programming_contract import (
    MUTATIONS,
    _exact,
    _model,
    _native_input,
    _returned,
)

CHECK = "jbv1_profile_laser_save"
BODY_KEYS = ("name", "user_bytes", "profile_mode", "sweep_association")
CF_TARGET = {"resource_id": PACKAGE+":id/cbCustomFrequencies", "package": PACKAGE,
             "class_name": "android.widget.CheckBox", "enabled": True, "clickable": True}


class _AssociationMismatch(Incomplete):
    pass


def _save_context(action, value, profile_mode, *, require_native_admission=True, option=LASER):
    option = require_option(option)
    if not valid_value(option, value) or type(profile_mode) is not int or profile_mode not in (1, 2, 3):
        return False
    control, caption, native_class, selected_checked = native_target(option, value)
    receipt = action.get("control_receipt") or {}
    checked_context = option in CHECKED_CONTEXT_OPTIONS
    expected_mode = "checked_context" if checked_context else "positive_context"
    expected_count = 6 if option in IMF_OFF_OPTIONS else 5
    if require_native_admission and (receipt.get("context_validated") != "true" or receipt.get("context_mode") != expected_mode
            or str(receipt.get("context_count")) != str(expected_count)):
        return False

    try:
        payload = json.loads(base64.b64decode(receipt["request_target_base64"], validate=True))
        if type(payload) is not dict:
            return False
        if checked_context:
            root = payload.get("context_root")
            if (payload.get("context_mode") != "checked_context" or type(root) is not dict
                    or root.get("package") != PACKAGE or not isinstance(root.get("bounds"), str) or not root["bounds"]
                    or (require_native_admission and (receipt.get("context_count") != "5" or receipt.get("checked_context_blank_count") != "1"
                        or receipt.get("checked_context_cache_clear_count") != "2"
                        or receipt.get("display_id") != "0" or receipt.get("context_root_bounds") != root["bounds"]))):
                return False
        elif "context_mode" in payload:
            return False
        expected = {"etName": ("Unknown", None), control: (caption, selected_checked),
                    "rbV4": ("Gen2 (v4.1)", True), "rbUSA": ("USA", True),
                    ("rbAllBogeys", "rbLogic", "rbAdvLogic")[profile_mode - 1]:
                        (("All-Bogeys", "Logic", "Adv Logic")[profile_mode - 1], True)}
        if option in IMF_OFF_OPTIONS:
            expected["cbIntersectionMgmtFilter"] = ("Intersection Mgmt Filter", False)
        contexts = payload["context"]
        if len(contexts) != len(expected):
            return False
        found = set()
        for item in contexts:
            selector = item["selector"]
            if type(selector) is not dict or not isinstance(selector.get("resource_id"), str):
                return False
            suffix = selector["resource_id"].removeprefix(PACKAGE + ":id/")
            if (suffix not in expected or suffix in found or selector.get("package") != PACKAGE
                    or selector.get("visible") is not True or selector.get("text") != expected[suffix][0]
                    or (expected[suffix][1] is not None and selector.get("checked") is not expected[suffix][1])):
                return False
            if type(option) is ProfileChoiceOption and suffix == control:
                if selector.get("class_name") != native_class or selector.get("enabled") is not True:
                    return False
            if checked_context and suffix == control:
                description = item.get("description", {})
                if (type(description) is not dict or selector.get("class_name") != "android.widget.CheckBox" or selector.get("enabled") is not True
                        or item.get("checkable") is not True or item.get("checked") is not value
                        or description.get("text") != "" or description.get("class") != "android.widget.CheckBox"
                        or description.get("package") != PACKAGE or description.get("resource-id") != PACKAGE + ":id/" + option.control):
                    return False
            found.add(suffix)
        return found == set(expected)
    except (ValueError, KeyError, TypeError, IndexError, binascii.Error):
        return False


def _association(witness, actions, records, *, identity, helper_hash, after_ns, before_ns):
    if (not isinstance(witness, list) or len(witness) != 3 or not isinstance(actions, list) or len(actions) != 2
            or _admit(witness, **identity) or any(row.get("observer_apk_sha256") != helper_hash for row in witness)
            or witness[0]["host_bounds_ns"][0] < after_ns or witness[-1]["host_bounds_ns"][1] > before_ns
            or any(witness[i]["host_bounds_ns"][1] > witness[i+1]["host_bounds_ns"][0] for i in range(2))):
        raise Incomplete("association peek lacks its complete actual ordered same-session reads")
    try:
        joined = complete_association(*(row["fields"] for row in witness))
    except Incomplete as exc:
        raise _AssociationMismatch("association peek did not preserve its full original logical body") from exc
    expected = deepcopy(witness[0]["fields"]["user_bytes"])
    expected[1] &= ~8
    if (not _exact(witness[1]["fields"]["user_bytes"], expected)
            or not _exact(witness[2]["fields"]["user_bytes"], witness[0]["fields"]["user_bytes"])):
        raise _AssociationMismatch("association peek changed a byte outside its staged CF panel bit")
    selector = CF_TARGET
    for index, action in enumerate(actions):
        receipt = action.get("control_receipt") or {}
        source = _native_input(witness[0], action, records, selector)
        expected_checked = bool(index)
        if (source is None or action.get("value") is not (not expected_checked)
                or receipt.get("target_role") != "checkable" or receipt.get("target_checkable") != "true"
                or receipt.get("expected_checked") is not expected_checked
                or receipt.get("guard_checked") != str(expected_checked).lower()
                or source.get("fields", {}).get("checked", {}).get("cbCustomFrequencies") is not expected_checked
                or not witness[index]["host_bounds_ns"][1] <= action["host_bounds_ns"][0]
                or not action["host_bounds_ns"][1] <= witness[index+1]["host_bounds_ns"][0]):
            raise Incomplete("association peek lacks its once-only guarded native checkbox actions")
    return joined


def grade_profile_save(events, before, action, after, *, original_model, baseline_event_index,
                       receipt_deadline_ns, workflow_deadline_ns, save_target,
                       event_end_index=None, observed_until_ns=None, association_witness=None,
                       association_actions=None, post_association_witness=None, post_association_actions=None, option=LASER):
    """Prove the selected staged field Save→13→11/12→fresh independent editor state.

    Both deadlines are fixed before input from the same Save operation. A native
    Save receipt is not delivery; a returned 12 is not Android acknowledgement.
    """
    option = require_option(option)
    model = _model(original_model)
    end = len(events) if event_end_index is None else event_end_index
    if (type(baseline_event_index) is not int or type(end) is not int or not 0 <= baseline_event_index < end <= len(events)
            or not _bounds(action.get("host_bounds_ns")) or any(type(n) is not int for n in
                (receipt_deadline_ns, workflow_deadline_ns))
            or not action["host_bounds_ns"][1] <= receipt_deadline_ns <= workflow_deadline_ns
            or (observed_until_ns is not None and (type(observed_until_ns) is not int
                or observed_until_ns < action["host_bounds_ns"][1]))):
        raise ValueError("profile Save requires its original clocks and closed source prefix")
    value = action.get("value")
    original_value = option.value(model["userBytes"])
    if not valid_value(option, value) or _exact(value, original_value):
        raise ValueError("profile Save must change the selected field to a different canonical value")
    target = option.target(model["userBytes"], value)
    expected_model = {**model, "userBytes": target}
    close = min(workflow_deadline_ns, observed_until_ns if observed_until_ns is not None else workflow_deadline_ns)
    proof = {"check": CHECK if option is LASER else "jbv1_profile_" + option.key.replace("-", "_") + "_save", "result": "INCOMPLETE", "expected_user_bytes": target,
             "receipt_deadline_ns": receipt_deadline_ns, "workflow_deadline_ns": workflow_deadline_ns,
             "source_end_ns": close, "baseline_event_index": baseline_event_index, "event_end_index": end,
             "scope": "one generated-profile " + option.label + " Save; original mode and sweeps; fresh independent six-byte reply and editor",
             "option": option.record(),
             "cold_restart_qualified": False, "full_byte_app_database_restoration": False,
             "notification_acceptance_is_app_ack": False}

    def result(status, reason, **extra):
        return {**proof, "result": status, "reason": reason, **extra}

    identity = {"session_id": before.get("session_id"), "boot_id": before.get("boot_id"), "package": PACKAGE}
    association = before.get("fields", {}).get("sweep_association")
    if association is None and association_witness is not None:
        try:
            if association_witness[0]["source_id"] != before.get("source_id"):
                raise ValueError("invalid association witness")
            association = _association(association_witness, association_actions, after, identity=identity,
                helper_hash=before.get("observer_apk_sha256"), after_ns=before["host_bounds_ns"][0],
                before_ns=action["host_bounds_ns"][0])["sweep_association"]
            proof["association_witness"] = deepcopy(association_witness)
            proof["observed_sweep_association"] = association
        except (ValueError, KeyError, TypeError, Incomplete):
            return result("INCOMPLETE", "profile association lacks its actual same-session unsaved reveal/revert")
    original_body = {"name": GENERATED_NAME, "user_bytes": model["userBytes"],
                     "profile_mode": {119: 1, 24: 2, 56: 3}.get(model["mode"]),
                     "sweep_association": before.get("fields", {}).get("sweep_association")}
    if (_admit([before], **identity) or _admit(after, **identity)
            or not association or original_body["profile_mode"] is None
            or any(not _exact(before.get("fields", {}).get(key), val) for key, val in original_body.items())
            or before.get("fields", {}).get("screen") != "programming"
            or not _exact(before.get("fields", {}).get(option.field), original_value)
            or before["host_bounds_ns"][1] > action["host_bounds_ns"][0]
            or before.get("observation_backend") != "observer"
            or not re.fullmatch(r"[a-f0-9]{64}", before.get("observer_apk_sha256", ""))
            or any(row.get("observer_apk_sha256") != before.get("observer_apk_sha256")
                   or row.get("observation_backend") != "observer" for row in after)):
        return result("INCOMPLETE", "profile Save lacks the original complete same-session editor body")
    source = _native_input(before, action, after, save_target)
    expected_body = {**original_body, "user_bytes": target}
    if (source is None or not _exact(source.get("fields", {}).get(option.field), value)
            or any(not _exact(source.get("fields", {}).get(key), val) for key, val in expected_body.items())
            or not _save_context(action, value, original_body["profile_mode"], option=option)):
        return result("INCOMPLETE", "profile Save lacks its accepted native target and complete staged editor body")
    relevant = {"detector_command", "notification_requested", "notification_accepted", "notification_delayed",
                "notification_dropped", "notification_skipped", "session_transport"}
    if any(row.get("state") in relevant and (type(row.get("hostMonotonicNs")) is not int
           or row["hostMonotonicNs"] <= close) for row in events[end:]):
        return result("INCOMPLETE", "closed profile source prefix omits an already observed callback")
    anchor = events[baseline_event_index]
    live = [row for row in events[:baseline_event_index] if row.get("state") == "session_transport"]
    if (not live or live[-1].get("active") is not True or not _command_valid(anchor, 0x11, b"")
            or not _exact(anchor.get("modelState"), model)
            or type(anchor.get("hostMonotonicNs")) is not int
            or anchor["hostMonotonicNs"] >= before["host_bounds_ns"][0]
            or type(anchor.get("transportGeneration")) is not int or anchor["transportGeneration"] < 0
            or type(anchor.get("commandSequence")) is not int or anchor["commandSequence"] <= 0):
        return result("INCOMPLETE", "profile baseline is not the original live independent six-byte query")
    commands, previous, sequence = [(baseline_event_index, anchor)], anchor["hostMonotonicNs"], anchor["commandSequence"]
    for index in range(baseline_event_index + 1, end):
        row = events[index]
        if row.get("state") == "session_transport" and row.get("active") is not True:
            return result("INCOMPLETE", "profile source transport retired or became uncertain")
        if row.get("state") != "detector_command":
            continue
        when, seq = row.get("hostMonotonicNs"), row.get("commandSequence")
        if type(when) is int and when > close:
            continue
        if (type(when) is not int or when < previous or type(seq) is not int or seq != sequence + 1
                or type(row.get("transportGeneration")) is not int or row["transportGeneration"] != anchor["transportGeneration"]):
            return result("INCOMPLETE", "profile commands are missing, reordered or from another generation")
        commands.append((index, row))
        previous, sequence = when, seq
    writes = [(index, row) for index, row in commands if row.get("commandID") == 0x13]
    if not writes:
        return result("INCOMPLETE", "no actual profile user-byte write reached the detector")
    if len(writes) != 1:
        return result("FAIL", "one profile Save produced duplicate or competing user-byte writes")
    write_index, write = writes[0]
    if not _command_valid(write, 0x13, bytes(target)) or write["hostMonotonicNs"] < action["host_bounds_ns"][0]:
        return result("FAIL", "profile write is malformed, wrong or pre-input")
    if write["hostMonotonicNs"] > receipt_deadline_ns:
        return result("INCOMPLETE", "profile write was not observed within its original receipt deadline")
    noop_modes = []
    for index, command in commands:
        ident = command.get("commandID")
        if not _exact(command.get("modelState"), model if index < write_index else expected_model):
            return result("FAIL", "profile Save changed a nonowned model field")
        if ident == 0x36:
            if (not _command_valid(command, 0x36, bytes([original_body["profile_mode"]]))
                    or not action["host_bounds_ns"][0] <= command["hostMonotonicNs"] <= receipt_deadline_ns):
                return result("FAIL", "profile mode request does not preserve the original mode")
            noop_modes.append(command)
        elif ident in MUTATIONS:
            return result("FAIL", "profile Save changed another detector control or sweep definition")
        if ident in {0x11, 0x41, 0x42} and not _command_valid(command, ident, b""):
            return result("FAIL", "profile query or stream lifecycle command is rejected or malformed")
    if len(noop_modes) > 1:
        return result("FAIL", "profile Save produced repeated unchanged-mode requests")
    pre = [(index, row) for index, row in commands if index < write_index and row.get("commandID") == 0x11]
    baseline, status, reason = _returned(events, baseline_event_index, write_index, pre, model["userBytes"],
        start_ns=anchor["hostMonotonicNs"], end_ns=write["hostMonotonicNs"])
    if status:
        return result(status, reason)
    if not any(row["accepted"]["hostMonotonicNs"] <= before["host_bounds_ns"][0] for row in baseline):
        return result("INCOMPLETE", "original profile editor precedes its independent six-byte reply")
    post = [(index, row) for index, row in commands if index > write_index and row.get("commandID") == 0x11]
    returned, status, reason = _returned(events, write_index, end, post, target,
        start_ns=write["hostMonotonicNs"], end_ns=close)
    if status:
        return result(status, reason)
    if min(row["requested"]["globalTxSequence"] for row in returned) <= max(row["requested"]["globalTxSequence"] for row in baseline):
        return result("INCOMPLETE", "profile readback reused an earlier notification identity")
    readback_ns = max(row["accepted"]["hostMonotonicNs"] for row in returned)
    post_joined = None
    if post_association_witness is not None or association_witness is not None:
        try:
            post_joined = _association(post_association_witness, post_association_actions, after, identity=identity,
                helper_hash=before.get("observer_apk_sha256"), after_ns=max(readback_ns, action["host_bounds_ns"][1]), before_ns=close)
            if post_joined["sweep_association"] != association or any(not _exact(post_joined[key], val) for key, val in
                    {**expected_body, "sweep_association": association}.items()):
                return result("FAIL", "post-read association peek changed the intended generated logical body")
        except _AssociationMismatch:
            return result("FAIL", "post-read association peek changed another captured editor field")
        except (Incomplete, ValueError, TypeError, KeyError, IndexError):
            return result("INCOMPLETE", "post-read editor lacks its complete guarded association peek and exact return")
    for row in after:
        if (row["host_bounds_ns"][0] < max(readback_ns, action["host_bounds_ns"][1])
                or row["host_bounds_ns"][1] > close or row.get("fields", {}).get("screen") != "programming"):
            continue
        fields = row["fields"]
        if all(_exact(fields.get(key), val) for key, val in {option.field: value, **expected_body}.items()):
            continue
        allowed_peek = False
        if post_joined is not None:
            revealed = post_association_witness[1]["fields"]
            allowed_peek = (post_association_actions[0]["host_bounds_ns"][0] <= row["host_bounds_ns"][0]
                and row["host_bounds_ns"][1] <= post_association_witness[-1]["host_bounds_ns"][1]
                and all(_exact(fields.get(key), revealed.get(key)) for key in
                    ("name", "user_bytes", "profile_mode", "sweep_association", option.field, "checked")))
        if not allowed_peek:
            return result("FAIL", "a later complete editor read contradicts the programmed body outside its guarded CF peek")
    ui = grade_state([row for row in after if row["host_bounds_ns"][1] <= close],
        {"screen": "programming", option.field: value, **expected_body}, **identity,
        start_ns=max(readback_ns, action["host_bounds_ns"][1]), deadline_ns=workflow_deadline_ns,
        check=proof["check"], observed_until_ns=observed_until_ns)
    return result(ui["result"], ui.get("reason", "actual profile write, independent six-byte reply and fresh editor agree"),
                  upstream_write=write, unchanged_mode_commands=noop_modes,
                  baseline_readbacks=baseline, readbacks=returned, app_readback=ui,
                  post_association_witness=post_association_witness, post_association_actions=post_association_actions)
