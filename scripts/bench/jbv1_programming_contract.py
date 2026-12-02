"""Offline proof for one JBV1 detector band-enable write and fresh readback.

This fixed V4.1038 contract never controls an app or detector. A native input
receipt, upstream command, returned bytes and fresh app UI are separate facts.
The runtime owns raw UI extraction, navigation, physical grading and recovery.
"""
from __future__ import annotations

import base64
import binascii
from copy import deepcopy
import hashlib
import json
import re

from jbv1 import Incomplete, PACKAGE, _admit, _bounds, grade_state
from jbv1_controls import VOLUME_KEYS, _command_valid, _packet

CHECK = "jbv1_detector_programming"
BAND_FIELDS = {(0, 0): "x_enabled", (0, 1): "k_enabled",
               (0, 2): "ka_enabled", (0, 3): "laser_enabled"}
MUTATIONS = {0x14, 0x15, 0x18, 0x32, 0x33, 0x34, 0x35, 0x36, 0x39}


def _exact(actual, expected):
    if type(actual) is not type(expected):
        return False
    if isinstance(expected, dict):
        return actual.keys() == expected.keys() and all(_exact(actual[key], value) for key, value in expected.items())
    if isinstance(expected, list):
        return len(actual) == len(expected) and all(_exact(a, b) for a, b in zip(actual, expected))
    return actual == expected


def _bytes(value):
    if (type(value) is not list or len(value) != 6
            or any(type(item) is not int or not 0 <= item <= 255 for item in value)
            or value[4:] != [255, 255]):
        raise ValueError("V4.1038 programming needs six bytes with unused bytes 4/5 equal FF")
    return deepcopy(value)


def _model(value):
    if (not isinstance(value, dict) or value.get("v1Version") != "4.1038"
            or type(value.get("schemaVersion")) is not int or value["schemaVersion"] != 1
            or type(value.get("mode")) is not int or not 0 <= value["mode"] <= 255
            or any(type(value.get(key)) is not int or not 0 <= value[key] <= 9 for key in VOLUME_KEYS)
            or type(value.get("sweepDefinitions")) is not list):
        raise ValueError("programming needs the complete fixed V4.1038 detector baseline")
    _bytes(value.get("userBytes"))
    return deepcopy(value)


def user_bytes_target(original_model, *, owned_bit, enabled):
    """Return a six-byte target changing only one supported band-enable bit."""
    model = _model(original_model)
    if type(owned_bit) not in (tuple, list) or any(type(item) is not int for item in owned_bit):
        raise ValueError("programming needs one explicit documented band-enable bit")
    bit = tuple(owned_bit)
    if bit not in BAND_FIELDS or type(enabled) is not bool:
        raise ValueError("programming needs one explicit documented band-enable bit and boolean")
    result = model["userBytes"]
    mask = 1 << bit[1]
    result[bit[0]] = result[bit[0]] | mask if enabled else result[bit[0]] & ~mask
    return result


def _target_description(receipt, prefix):
    return {key: receipt.get(prefix + key.replace("-", "_")) for key in
            ("package", "resource-id", "text", "content-desc", "class", "bounds")}


def _native_input(before, action, records, save_target):
    """Bind the actual controller selector/target to its independent source UI."""
    receipt = action.get("control_receipt") or {}
    sources = [row for row in records if row.get("source_id") == action.get("source_id")]
    if before.get("source_id") == action.get("source_id") and not sources:
        sources = [before]
    if len(sources) != 1:
        return None
    source = sources[0]
    raw_source = action.get("raw_source") or {}
    if (action.get("input_method") != "semantic_click" or action.get("outcome") == "error"
            or receipt.get("control_action") != "click" or receipt.get("action_id") != "16"
            or receipt.get("boot_id") != before.get("boot_id")
            or receipt.get("observer_apk_sha256") != before.get("observer_apk_sha256")
            or any(receipt.get(key) is not True for key in ("accepted", "action_attempted", "response_admitted"))
            or any(action.get(key) != before.get(key) for key in ("session_id", "boot_id"))
            or source["host_bounds_ns"][1] > action["host_bounds_ns"][0]
            or raw_source.get("sha256") != source.get("ui_xml_sha256")
            or raw_source.get("host_bounds_ns") != source.get("host_bounds_ns")
            or raw_source.get("boot_id") != source.get("boot_id")
            or raw_source.get("foreground_activity") != source.get("foreground_activity")
            or receipt.get("target_package") != PACKAGE or receipt.get("anchor_package") != PACKAGE):
        return None
    try:
        encoded = receipt["request_target_base64"]
        if not isinstance(encoded, str) or len(encoded) > 90_000:
            return None
        payload = json.loads(base64.b64decode(encoded, validate=True))
        path, selector = payload["path"], payload["selector"]
        if (not isinstance(path, list) or not path or not _exact(selector, save_target)
                or path[0] != _target_description(receipt, "anchor_")):
            return None
        if payload.get("checkable_target") is True:
            target = payload["guard"]
        else:
            steps = payload["target_steps"]
            if type(steps) is not int or not 0 <= steps < len(path):
                return None
            target = path[steps]
        if target != _target_description(receipt, "target_"):
            return None
        aliases = {"resource_id": "resource-id", "content_desc": "content-desc", "class_name": "class"}
        for key, value in save_target.items():
            if key in {"enabled", "visible", "clickable", "checked", "selected"}:
                continue  # These are admitted by the native controller, not text attributes.
            if path[0].get(aliases.get(key, key)) != value:
                return None
        actual = action.get("target") or {}
        if any(actual.get(key) != target[aliases.get(key, key)] for key in ("resource_id", "text", "content_desc")):
            return None
        bounds = actual.get("bounds")
        if (not isinstance(bounds, list) or len(bounds) != 4 or any(type(v) is not int for v in bounds)
                or target["bounds"] != f"[{bounds[0]},{bounds[1]}][{bounds[2]},{bounds[3]}]"):
            return None
    except (ValueError, TypeError, KeyError, IndexError, binascii.Error):
        return None
    return source


def _is_response(event):
    value = event.get("payloadHex")
    if not isinstance(value, str):
        return False
    try:
        raw = bytes.fromhex(value)
        return len(raw) >= 4 and raw[3] == 0x12
    except ValueError:
        return re.match(r"^AA[0-9A-F]{4}12", value.upper()) is not None


def _fnv(raw):
    value = 2_166_136_261
    for byte in raw:
        value = ((value ^ byte) * 16_777_619) & 0xFFFFFFFF
    return f"{value:08X}"


def _returned(events, start_index, end_index, queries, wanted, *, start_ns, end_ns):
    """Admit every supplied user-byte response, including later contradictions.

    A fixed-value query cohort needs an independent query and actual accepted
    reply. It does not invent a delivery deadline for each repeated identical poll.
    """
    requested, accepted, sequences, last_sequence = {}, [], set(), 0
    for index in range(start_index + 1, end_index):
        event = events[index]
        if not _is_response(event) or event.get("state") not in {
                "notification_requested", "notification_accepted", "notification_delayed",
                "notification_dropped", "notification_skipped"}:
            continue
        when = event.get("hostMonotonicNs")
        if type(when) is not int or when < start_ns:
            return [], "INCOMPLETE", "user-byte response lacks an ordered actual callback time"
        if when > end_ns:
            continue
        raw = _packet(event)
        if (raw is None or raw[1:4] != bytes.fromhex("D6EA12") or len(raw) != 13
                or event.get("characteristic") != "B2CE" or list(raw[5:-2]) != wanted):
            return [], "FAIL", "returned user bytes have the wrong six bytes, header, length or checksum"
        sequence = event.get("globalTxSequence")
        if (type(sequence) is not int or sequence <= 0 or event.get("stimulusSequence") is not None
                or event.get("emissionOrdinal") is not None
                or event.get("payloadSha256") != hashlib.sha256(raw).hexdigest()
                or event.get("payloadFnv1a32") != _fnv(raw)):
            return [], "INCOMPLETE", "user-byte reply lacks its actual untagged notification identity"
        state = event["state"]
        if state == "notification_requested":
            if sequence in requested or sequence <= last_sequence:
                return [], "FAIL", "a returned reply notification identity was reused or reordered"
            eligible = [(i, query) for i, query in queries if i < index and query["hostMonotonicNs"] <= when]
            if not eligible:
                return [], "INCOMPLETE", "user-byte reply was queued without an earlier independent query"
            requested[sequence] = (index, event, eligible[-1][1])
            last_sequence = sequence
        elif state == "notification_accepted":
            pending = requested.get(sequence)
            attempted = event.get("attemptedHostMonotonicNs")
            if (pending is None or sequence in sequences or type(attempted) is not int
                    or not pending[1]["hostMonotonicNs"] <= attempted <= when
                    or any(event.get(key) != pending[1].get(key) for key in
                           ("payloadHex", "payloadSha256", "payloadFnv1a32", "characteristic"))):
                return [], "INCOMPLETE", "accepted reply has no unique matching queued identity and time"
            sequences.add(sequence)
            accepted.append({"query": pending[2], "requested": pending[1], "accepted": event,
                             "event_index": index, "user_bytes": deepcopy(wanted)})
        elif state in {"notification_dropped", "notification_skipped"}:
            return [], "INCOMPLETE", "user-byte reply was dropped or skipped"
    if not accepted:
        return [], "INCOMPLETE", "no independent user-byte query and locally accepted canonical six-byte reply"
    if set(requested) != sequences:
        return [], "INCOMPLETE", "a queued user-byte response has no acceptance in the closed observation window"
    return accepted, None, None


def find_user_bytes_baseline(events, original_model, *, before_ns, after_event_index=0):
    """Find a fresh independent pre-input read without manufacturing an input.

    The returned index can be journaled before the first UI mutation and reused
    by the transaction grader. Unknown retirement time always blocks admission.
    """
    model = _model(original_model)
    if (type(before_ns) is not int or before_ns <= 0 or type(after_event_index) is not int
            or not 0 <= after_event_index <= len(events)):
        raise ValueError("programming baseline needs a positive clock and actual source boundary")
    eligible = [(i, event) for i, event in enumerate(events[after_event_index:], after_event_index)
                if event.get("state") == "detector_command" and event.get("commandID") == 0x11
                and type(event.get("hostMonotonicNs")) is int and event["hostMonotonicNs"] < before_ns]
    if not eligible:
        raise Incomplete("no actual independent user-byte baseline request")
    index, query = eligible[-1]
    transport = [event for event in events[:index] if event.get("state") == "session_transport"]
    generation, sequence, when = query.get("transportGeneration"), query.get("commandSequence"), query["hostMonotonicNs"]
    if (not transport or transport[-1].get("active") is not True or not _command_valid(query, 0x11, b"")
            or not _exact(query.get("modelState"), model) or type(generation) is not int or generation < 0
            or type(sequence) is not int or sequence <= 0):
        raise Incomplete("user-byte baseline lacks a canonical request and live original model/session")
    for event in events[index+1:]:
        now = event.get("hostMonotonicNs")
        if type(now) is int and now >= before_ns:
            continue
        if event.get("state") == "session_transport" and event.get("active") is not True:
            raise Incomplete("user-byte baseline transport retired or became uncertain")
        if event.get("state") != "detector_command":
            continue
        seq = event.get("commandSequence")
        if (type(now) is not int or now < when or type(seq) is not int or seq != sequence + 1
                or type(event.get("transportGeneration")) is not int or event["transportGeneration"] != generation
                or not _exact(event.get("modelState"), model) or event.get("commandID") in MUTATIONS | {0x13}):
            raise Incomplete("user-byte baseline has missing, changed or unowned detector state")
        if event.get("commandID") in {0x41, 0x42} and not _command_valid(event, event["commandID"], b""):
            raise Incomplete("user-byte baseline has a malformed stream lifecycle request")
        when, sequence = now, seq
    readbacks, status, reason = _returned(events, index, len(events), [(index, query)], model["userBytes"],
                                         start_ns=query["hostMonotonicNs"], end_ns=before_ns-1)
    if status:
        raise Incomplete(reason)
    return {"baseline_event_index": index, "query": query, "readbacks": readbacks,
            "readback_ns": max(row["accepted"]["hostMonotonicNs"] for row in readbacks),
            "original_model": model, "transport_generation": generation}


def grade_user_bytes_programming(events, before, action, after, *, original_model, expected_user_bytes,
                                 owned_bit, baseline_event_index, deadline_ns, save_target, save_route,
                                 event_end_index=None, observed_until_ns=None):
    """Join one actual one-bit write, independent six-byte readback and fresh UI.

    ``baseline_event_index`` anchors the pre-input 11 request. ``event_end_index``
    is an exclusive lexical prefix retained by the runtime at closure; the final
    analyzer must supply its original ``observed_until_ns`` too. Restoration uses
    this same function with the changed model as baseline and original bytes as
    target. No app reopening, physical result or real-detector claim is inferred.
    """
    model, target = _model(original_model), _bytes(expected_user_bytes)
    if (type(owned_bit) not in (tuple, list) or any(type(v) is not int for v in owned_bit)
            or tuple(owned_bit) not in BAND_FIELDS):
        raise ValueError("programming needs one explicit documented band-enable bit")
    bit, field = tuple(owned_bit), BAND_FIELDS[tuple(owned_bit)]
    enabled = bool(target[bit[0]] & (1 << bit[1]))
    if target == model["userBytes"] or target != user_bytes_target(model, owned_bit=bit, enabled=enabled):
        raise ValueError("programming target must change exactly the one owned band-enable bit")
    if (save_route not in {"immediate_toggle", "staged_save"} or not isinstance(save_target, dict)
            or save_target.get("package") != PACKAGE
            or not any(isinstance(save_target.get(key), str) and save_target[key]
                       for key in ("resource_id", "text", "content_desc"))
            or not isinstance(action, dict) or not _bounds(action.get("host_bounds_ns"))
            or type(deadline_ns) is not int or deadline_ns < action["host_bounds_ns"][1]):
        raise ValueError("programming needs its actual input route, selector and original response deadline")
    end = len(events) if event_end_index is None else event_end_index
    if (type(baseline_event_index) is not int or type(end) is not int
            or not 0 <= baseline_event_index < end <= len(events)
            or (observed_until_ns is not None and (type(observed_until_ns) is not int
                                                  or observed_until_ns < action["host_bounds_ns"][1]))):
        raise ValueError("programming needs an actual baseline and exclusive closed source boundary")
    proof = {"check": CHECK, "result": "INCOMPLETE", "owned_bit": list(bit), "ui_field": field,
             "expected_user_bytes": target, "original_model": model, "action": action,
             "scope": "V4.1038 one band-enable bit; actual command/readback and fresh same-app UI",
             "notification_acceptance_is_app_ack": False, "physical_qualification": False,
             "nonowned_preservation_scope": "unchanged complete detector model; no independent saved-volume or sweep readback claim",
             "app_reopen_qualified": False, "baseline_event_index": baseline_event_index,
             "event_end_index": end, "save_route": save_route, "save_target": save_target}

    def result(status, reason):
        return {**proof, "result": status, "reason": reason}

    identity = {"session_id": before.get("session_id"), "boot_id": before.get("boot_id"), "package": PACKAGE}
    if (_admit([before], **identity) or _admit(after, **identity)
            or any(row.get("source_id") == before.get("source_id") and not _exact(row, before) for row in after)
            or before.get("observation_backend") != "observer"
            or not re.fullmatch(r"[a-f0-9]{64}", before.get("observer_apk_sha256", ""))
            or any(row.get("observer_apk_sha256") != before["observer_apk_sha256"]
                   or row.get("observation_backend") != "observer" for row in after)
            or before["host_bounds_ns"][1] > action["host_bounds_ns"][0]
            or before.get("fields", {}).get(field) is not (not enabled)
            or field in before.get("field_errors", {})
            or before.get("fields", {}).get("screen") not in {"v1", "programming"}):
        return result("INCOMPLETE", "no complete original same-session app band-state baseline")
    source = _native_input(before, action, after, save_target)
    if (source is None or action.get("value") is not enabled
            or (save_route == "staged_save" and source.get("fields", {}).get(field) is not enabled)
            or (save_route == "immediate_toggle" and type(source.get("fields", {}).get(field)) is bool
                and source["fields"][field] is enabled)):
        return result("INCOMPLETE", "write dispatch lacks its actual accepted native selector/source receipt")
    candidates = [action["host_bounds_ns"][1], *(row["host_bounds_ns"][1] for row in after
                  if row["host_bounds_ns"][1] <= deadline_ns),
                  *(event["hostMonotonicNs"] for event in events[:end]
                    if type(event.get("hostMonotonicNs")) is int and event["hostMonotonicNs"] <= deadline_ns)]
    close = min(deadline_ns, observed_until_ns if observed_until_ns is not None else max(candidates))
    proof["source_end_ns"] = close
    if any(type(event.get("hostMonotonicNs")) is int and event["hostMonotonicNs"] <= close
           and event.get("state") in {"detector_command", "notification_requested", "notification_accepted",
                                      "session_transport"} for event in events[end:]):
        return result("INCOMPLETE", "closed source prefix omits an already observed callback")
    anchor = events[baseline_event_index]
    if (anchor.get("state") != "detector_command" or not _command_valid(anchor, 0x11, b"")
            or not _exact(anchor.get("modelState"), model)
            or type(anchor.get("hostMonotonicNs")) is not int
            or anchor["hostMonotonicNs"] >= before["host_bounds_ns"][0]):
        return result("INCOMPLETE", "baseline is not a canonical independent pre-input user-byte query")
    transport = [event for event in events[:baseline_event_index] if event.get("state") == "session_transport"]
    if not transport or transport[-1].get("active") is not True:
        return result("INCOMPLETE", "baseline has no positive live upstream transport owner")
    generation, sequence, previous = anchor.get("transportGeneration"), anchor.get("commandSequence"), anchor["hostMonotonicNs"]
    if type(generation) is not int or generation < 0 or type(sequence) is not int or sequence <= 0:
        return result("INCOMPLETE", "baseline lacks its actual upstream generation and command sequence")
    commands = [(baseline_event_index, anchor)]
    for index in range(baseline_event_index + 1, end):
        event = events[index]
        if event.get("state") == "session_transport" and event.get("active") is not True:
            return result("INCOMPLETE", "upstream transport retired or is uncertain inside the source prefix")
        if event.get("state") != "detector_command":
            continue
        when, seq = event.get("hostMonotonicNs"), event.get("commandSequence")
        if type(when) is int and when > close:
            continue
        if (type(when) is not int or when < previous or type(seq) is not int or seq != sequence + 1
                or type(event.get("transportGeneration")) is not int or event["transportGeneration"] != generation):
            return result("INCOMPLETE", "source commands are missing, reordered or from another generation")
        commands.append((index, event))
        previous, sequence = when, seq
    writes = [(i, event) for i, event in commands if event.get("commandID") == 0x13]
    if not writes:
        return result("INCOMPLETE", "no actual user-byte write reached the detector")
    if len(writes) != 1:
        return result("FAIL", "one admitted input produced duplicate or competing user-byte writes")
    write_index, write = writes[0]
    if (write["hostMonotonicNs"] < action["host_bounds_ns"][0]
            or not _command_valid(write, 0x13, bytes(target))):
        return result("FAIL", "user-byte write is rejected, malformed, pre-input or differs from the exact target")
    expected_model = {**model, "userBytes": target}
    for index, command in commands:
        if (command.get("commandID") in MUTATIONS
                or not _exact(command.get("modelState"), model if index < write_index else expected_model)):
            return result("FAIL", "programming changed a nonowned model field or another detector control")
        if command.get("commandID") in {0x11, 0x41, 0x42} and not _command_valid(command, command["commandID"], b""):
            return result("FAIL", "an actual user-byte query or stream lifecycle request is rejected or malformed")
    pre_queries = [(i, event) for i, event in commands if i < write_index and event.get("commandID") == 0x11]
    baseline, status, reason = _returned(events, baseline_event_index, write_index, pre_queries, model["userBytes"],
                                       start_ns=anchor["hostMonotonicNs"], end_ns=write["hostMonotonicNs"])
    if status:
        return result(status, reason)
    if not any(row["accepted"]["hostMonotonicNs"] <= before["host_bounds_ns"][0] for row in baseline):
        return result("INCOMPLETE", "original UI precedes its independent six-byte baseline reply")
    queries = [(i, event) for i, event in commands if i > write_index and event.get("commandID") == 0x11]
    returned, status, reason = _returned(events, write_index, end, queries, target,
                                       start_ns=write["hostMonotonicNs"], end_ns=close)
    proof.update(transport_generation=generation, expected_model=expected_model, upstream_write=write,
                 baseline_readbacks=baseline, read_queries=[event for _, event in queries], user_bytes_readbacks=returned,
                 stream_lifecycle_commands=[event for _, event in commands if event.get("commandID") in {0x41, 0x42}])
    if status:
        return result(status, reason)
    if min(row["requested"]["globalTxSequence"] for row in returned) <= max(
            row["requested"]["globalTxSequence"] for row in baseline):
        return result("INCOMPLETE", "reply notification identities were reused across the programming transaction")
    readback_ns = max(row["accepted"]["hostMonotonicNs"] for row in returned)
    ui_expected = {"screen": before["fields"]["screen"], field: enabled}
    if ui_expected["screen"] == "v1":
        if before["fields"].get("connected") is not True:
            return result("INCOMPLETE", "main-screen baseline lacks positive app connection evidence")
        ui_expected["connected"] = True
    app = grade_state([row for row in after if row["host_bounds_ns"][1] <= close], ui_expected, **identity,
                      start_ns=max(readback_ns, action["host_bounds_ns"][1]), deadline_ns=deadline_ns,
                      check=CHECK, observed_until_ns=observed_until_ns)
    if app["result"] == "PASS":
        witness = app["witness"]
        if any(row["host_bounds_ns"][0] >= witness["host_bounds_ns"][1]
               and row["host_bounds_ns"][1] <= close and field not in row.get("field_errors", {})
               and type(row["fields"].get(field)) is bool and row["fields"][field] is not enabled
               for row in after):
            return result("FAIL", "a later complete app readback contradicts the confirmed programmed bit")
    return {**proof, "result": app["result"], "app_readback": app,
            "reason": app.get("reason", "actual one-bit write, independent full readback and fresh app UI agree")}
