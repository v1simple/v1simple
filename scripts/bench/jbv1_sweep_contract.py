"""Fresh JBV1 sweep reads after an owned Custom Frequencies stimulus.

This fixed V4.1038, two-slot fixture contract never sends an input. It qualifies
13/19/20/16/17 and returned app table data, not 15 writes, calibration, a CF UI
indicator, or radio delivery from local notification acceptance alone.
"""
from __future__ import annotations

from copy import deepcopy
import hashlib
import re

from jbv1 import PACKAGE, _admit, _bounds
from jbv1_controls import _command_valid, _packet
from jbv1_programming_contract import (MUTATIONS, _exact, _fnv, _is_response, _model,
                                       _native_input, _returned, find_user_bytes_baseline)

READ_CHECK = "jbv1_sweep_read"
RESTORE_CHECK = "jbv1_sweep_read_restoration"
MAIN_KEYS = ("screen", "connected", "device_generation", "app_info", "programming_profile_label")


def cf_user_bytes_target(model, *, enabled):
    """CF is user byte 1 bit 3, inverted: zero enables the Gen2 filter."""
    state = _model(model)
    if type(enabled) is not bool:
        raise ValueError("CF stimulus needs a boolean enabled value")
    target = state["userBytes"]
    target[1] = target[1] & ~0x08 if enabled else target[1] | 0x08
    return target


def _sweeps(model):
    rows = model["sweepDefinitions"]
    if (len(rows) != 2 or any(not isinstance(row, dict) or set(row) != {"index", "lowerMHz", "upperMHz"}
            or any(type(row[key]) is not int for key in row) or row["index"] != index
            or not 0 < row["lowerMHz"] < row["upperMHz"] <= 65535 for index, row in enumerate(rows))):
        raise ValueError("sweep reads need the fixture's complete original two indexed definitions")
    return deepcopy(rows)


def _prepare(events, before, actions, after, model, baseline_index, deadline, target, end, observed_until, check):
    proof = {"check": check, "result": "INCOMPLETE", "original_model": model,
             "scope": "V4.1038 CF as an owned sweep-read stimulus; independent returned table and app UI",
             "sweep_writes_qualified": False, "cf_ui_indicator_qualified": False,
             "app_catalog_preservation_qualified": False,
             "notification_acceptance_is_app_ack": False, "physical_qualification": False,
             "sections_scope": "fixed fixture sections; no invented fresh 22 request",
             "baseline_event_index": baseline_index, "event_end_index": end}
    identity = {"session_id": before.get("session_id"), "boot_id": before.get("boot_id"), "package": PACKAGE}
    if (_admit([before], **identity) or _admit(after, **identity)
            or any(row.get("source_id") == before.get("source_id") and not _exact(row, before) for row in after)
            or before.get("observation_backend") != "observer"
            or not re.fullmatch(r"[a-f0-9]{64}", before.get("observer_apk_sha256", ""))
            or any(row.get("observation_backend") != "observer"
                   or row.get("observer_apk_sha256") != before["observer_apk_sha256"] for row in after)):
        return proof, [], [], "INCOMPLETE", "app evidence is unbound or from another session/helper"
    fields = before["fields"]
    if (fields.get("screen") != "v1" or fields.get("connected") is not True
            or fields.get("device_generation") != "GN2"
            or any(not isinstance(fields.get(key), str) or not fields[key] for key in MAIN_KEYS[3:])
            or set(MAIN_KEYS) & before.get("field_errors", {}).keys()
            or before["host_bounds_ns"][1] > actions[0]["host_bounds_ns"][0]):
        return proof, [], [], "INCOMPLETE", "CF read lacks the original positive main-screen context"
    for index, action in enumerate(actions):
        if (action.get("value") is not (index == 0)
                or _native_input(before, action, after, target) is None
                or index and actions[index-1]["host_bounds_ns"][1] > action["host_bounds_ns"][0]):
            return proof, [], [], "INCOMPLETE", "CF input lacks its actual once-only native selector/source receipt"
    candidates = [actions[-1]["host_bounds_ns"][1], *(row["host_bounds_ns"][1] for row in after
                  if row["host_bounds_ns"][1] <= deadline),
                  *(row["hostMonotonicNs"] for row in events[:end]
                    if type(row.get("hostMonotonicNs")) is int and row["hostMonotonicNs"] <= deadline)]
    close = min(deadline, observed_until if observed_until is not None else max(candidates))
    proof["source_end_ns"] = close
    if any(type(row.get("hostMonotonicNs")) is int and row["hostMonotonicNs"] <= close
           and row.get("state") in {"detector_command", "notification_requested", "notification_accepted", "session_transport"}
           for row in events[end:]):
        return proof, [], [], "INCOMPLETE", "closed source prefix omits an already observed callback"
    try:
        baseline = find_user_bytes_baseline(events[:end], model, before_ns=before["host_bounds_ns"][0])
    except Exception as exc:
        from behavior_state import Incomplete
        if not isinstance(exc, Incomplete):
            raise
        return proof, [], [], "INCOMPLETE", str(exc)
    if baseline["baseline_event_index"] != baseline_index:
        return proof, [], [], "INCOMPLETE", "CF stimulus does not retain its actual original readback anchor"
    proof["baseline_readback"] = baseline
    anchor = events[baseline_index]
    queue_order = {"notification_requested": (0,0), "notification_accepted": (0,0)}
    for row in events[baseline_index+1:end]:
        state = row.get("state")
        if state not in queue_order:
            continue
        now, seq = row.get("hostMonotonicNs"), row.get("globalTxSequence")
        if type(now) is int and now > close:
            continue
        queue_sequence, queue_time = queue_order[state]
        if (type(now) is not int or now < queue_time or type(seq) is not int or seq <= queue_sequence):
            return proof, [], [], "INCOMPLETE", "notification identities are missing, reused or reordered across CF cohorts"
        queue_order[state] = seq, now
    commands = [(baseline_index, anchor)]
    sequence, when, generation = anchor["commandSequence"], anchor["hostMonotonicNs"], baseline["transport_generation"]
    for index in range(baseline_index+1, end):
        row = events[index]
        if row.get("state") == "session_transport" and row.get("active") is not True:
            return proof, [], [], "INCOMPLETE", "upstream transport retired or became uncertain"
        if row.get("state") != "detector_command":
            continue
        now, seq = row.get("hostMonotonicNs"), row.get("commandSequence")
        if type(now) is int and now > close:
            continue
        if (type(now) is not int or now < when or type(seq) is not int or seq != sequence+1
                or type(row.get("transportGeneration")) is not int or row["transportGeneration"] != generation):
            return proof, [], [], "INCOMPLETE", "CF callback stream lost order, completeness or its generation"
        commands.append((index, row))
        when, sequence = now, seq
    writes = [(index, row) for index, row in commands if row.get("commandID") == 0x13]
    if len(writes) < len(actions):
        return proof, commands, writes, "INCOMPLETE", "no actual owned CF user-byte write reached the detector"
    if len(writes) != len(actions):
        return proof, commands, writes, "FAIL", "CF input produced duplicate or competing user-byte writes"
    enabled_bytes = cf_user_bytes_target(model, enabled=True)
    for position, (_index, write) in enumerate(writes):
        wanted = enabled_bytes if position == 0 else model["userBytes"]
        if (write["hostMonotonicNs"] < actions[position]["host_bounds_ns"][0]
                or position+1 < len(actions) and write["hostMonotonicNs"] >= actions[position+1]["host_bounds_ns"][0]
                or not _command_valid(write, 0x13, bytes(wanted))):
            return proof, commands, writes, "FAIL", "CF write is malformed, unowned, rejected or changes other bits"
    for index, row in commands:
        count = sum(index >= write_index for write_index, _write in writes)
        expected = model if count % 2 == 0 else {**model, "userBytes": enabled_bytes}
        if row.get("commandID") in MUTATIONS or not _exact(row.get("modelState"), expected):
            return proof, commands, writes, "FAIL", "CF stimulus changed another detector control or either original sweep"
        if row.get("commandID") in {0x11, 0x16, 0x19, 0x22, 0x41, 0x42} and not _command_valid(row, row["commandID"], b""):
            return proof, commands, writes, "FAIL", "CF read query or stream lifecycle request is rejected or malformed"
    proof.update(transport_generation=generation, cf_enabled_user_bytes=enabled_bytes,
                 upstream_writes=[row for _index, row in writes])
    return proof, commands, writes, None, None


def _arguments(events, before, actions, original_model, baseline_index, deadline, target, end, observed_until):
    model = _model(original_model)
    _sweeps(model)
    if model["userBytes"][1] & 0x08 == 0:
        raise ValueError("the selected CF read stimulus requires an originally disabled filter")
    if (not isinstance(before, dict) or any(not isinstance(action, dict) or not _bounds(action.get("host_bounds_ns"))
                                          for action in actions)
            or type(deadline) is not int or deadline < actions[-1]["host_bounds_ns"][1]
            or not isinstance(target, dict) or target.get("package") != PACKAGE
            or not any(isinstance(target.get(key), str) and target[key] for key in ("resource_id", "text", "content_desc"))):
        raise ValueError("CF proof needs its actual input target and original bounded response deadline")
    end = len(events) if end is None else end
    if (type(baseline_index) is not int or type(end) is not int or not 0 <= baseline_index < end <= len(events)
            or observed_until is not None and (type(observed_until) is not int
                                               or observed_until < actions[-1]["host_bounds_ns"][1])):
        raise ValueError("CF proof needs its original anchor and exclusive closed source prefix")
    return model, end


def _sweep_id(event):
    value = event.get("payloadHex")
    if not isinstance(value, str):
        return None
    try:
        raw = bytes.fromhex(value)
        return raw[3] if len(raw) >= 4 and raw[3] in {0x17, 0x20, 0x65, 0x66} else None
    except ValueError:
        match = re.match(r"^AA[0-9A-F]{4}(17|20|65|66)", value.upper())
        return int(match[1], 16) if match else None


def _sweep_replies(events, commands, write_index, sweeps, close, baseline_sequence):
    pending, accepted, seen, previous = {}, [], set(), baseline_sequence
    accepted_sequence, accepted_time = baseline_sequence, 0
    for index in range(write_index+1, len(events)):
        event, packet_id = events[index], _sweep_id(events[index])
        if packet_id is None or event.get("state") not in {"notification_requested", "notification_accepted",
                "notification_delayed", "notification_dropped", "notification_skipped"}:
            continue
        when = event.get("hostMonotonicNs")
        if type(when) is not int:
            return [], "INCOMPLETE", "sweep reply lacks its actual callback time"
        if when > close:
            continue
        raw, sequence = _packet(event), event.get("globalTxSequence")
        destination = 0xD8 if packet_id == 0x66 else 0xD6
        width = 5 if packet_id == 0x17 else 1
        if (raw is None or raw[1:4] != bytes((destination,0xEA,packet_id)) or len(raw) != width+7
                or event.get("characteristic") != "B2CE"):
            return [], "FAIL", "sweep reply has an invalid canonical header, width or checksum"
        data = list(raw[5:-2])
        if packet_id == 0x20 and data != [len(sweeps)-1]:
            return [], "FAIL", "returned maximum index does not describe the original two-slot fixture"
        if packet_id == 0x65 and data != [0x19] or packet_id == 0x66 and data != [0x16]:
            return [], "FAIL", "sweep rejection or Busy reply names an unexpected request"
        if packet_id == 0x17:
            slot = data[0] & 0x3F
            if slot >= len(sweeps) or data != [0x80 | slot, sweeps[slot]["upperMHz"] >> 8,
                    sweeps[slot]["upperMHz"] & 255, sweeps[slot]["lowerMHz"] >> 8, sweeps[slot]["lowerMHz"] & 255]:
                return [], "FAIL", "returned sweep index or complete edges differ from the original table"
        if (type(sequence) is not int or sequence <= 0 or event.get("stimulusSequence") is not None
                or event.get("emissionOrdinal") is not None
                or event.get("payloadSha256") != hashlib.sha256(raw).hexdigest()
                or event.get("payloadFnv1a32") != _fnv(raw)):
            return [], "INCOMPLETE", "sweep reply lacks its actual untagged notification identity"
        if event["state"] == "notification_requested":
            request_id = 0x19 if packet_id in {0x20,0x65} else 0x16
            queries = [(i,row) for i,row in commands if write_index < i < index and row.get("commandID") == request_id
                       and row["hostMonotonicNs"] <= when]
            if sequence in pending or sequence <= previous or not queries:
                return [], "INCOMPLETE", "sweep reply is reused, reordered or queued without its fresh query"
            pending[sequence] = (event, queries[-1], packet_id, data)
            previous = sequence
        elif event["state"] == "notification_accepted":
            request = pending.get(sequence)
            attempted = event.get("attemptedHostMonotonicNs")
            if (request is None or sequence in seen or type(attempted) is not int
                    or sequence <= accepted_sequence or when < accepted_time
                    or not request[0]["hostMonotonicNs"] <= attempted <= when
                    or any(event.get(key) != request[0].get(key) for key in
                           ("payloadHex", "payloadSha256", "payloadFnv1a32", "characteristic"))):
                return [], "INCOMPLETE", "accepted sweep reply lacks its matching queued identity and clock"
            seen.add(sequence)
            accepted_sequence, accepted_time = sequence, when
            accepted.append({"event_index":index,"accepted":event,"requested":request[0],
                             "query_index":request[1][0],"query":request[1][1],"packet_id":packet_id,"data":data})
        elif event["state"] in {"notification_dropped", "notification_skipped"}:
            return [], "INCOMPLETE", "sweep reply was dropped or skipped"
    if not pending or set(pending) != seen:
        return [], "INCOMPLETE", "sweep query has no complete locally accepted response cohort"
    rejected = [row for row in accepted if row["packet_id"] == 0x65]
    maximum = [row for row in accepted if row["packet_id"] == 0x20]
    if not maximum:
        return [], "INCOMPLETE", "no actual post-CF maximum-index query and response"
    if any(not any(reply["query_index"] > rejection["event_index"]
                   and reply["query"]["hostMonotonicNs"] >= rejection["accepted"]["hostMonotonicNs"] for reply in maximum)
           for rejection in rejected):
        return [], "INCOMPLETE", "rejected maximum-index request has no actual later retry and response"
    definitions = [row for row in accepted if row["packet_id"] == 0x17]
    for _index, query in commands:
        if _index <= write_index or query.get("commandID") != 0x16:
            continue
        if not any(row["event_index"] < _index and row["accepted"]["hostMonotonicNs"] <= query["hostMonotonicNs"] for row in maximum):
            return [], "INCOMPLETE", "definitions were requested before an actual returned maximum index"
    cohorts = {row["query_index"] for row in definitions}
    if not any({row["data"][0]&0x3F for row in definitions if row["query_index"] == query} == set(range(len(sweeps)))
               for query in cohorts):
        return [], "INCOMPLETE", "fresh definitions query did not return every index through the last slot"
    return accepted, None, None


def _app(records, expected, *, start, deadline, close, observed_until, check):
    """Use typed actual UI data; bool indices cannot stand in for integer zero."""
    base = {"check":check,"result":"INCOMPLETE","expected":deepcopy(expected),"window_ns":[start,deadline]}
    complete = [row for row in records if row["host_bounds_ns"][0] >= start
                and row["host_bounds_ns"][1] <= min(deadline,close)
                and expected.keys() <= row["fields"].keys()
                and not expected.keys() & row.get("field_errors",{}).keys()]
    matches = [row for row in complete if all(_exact(row["fields"][key],value) for key,value in expected.items())]
    if matches:
        first = matches[0]
        if any(row["host_bounds_ns"][0] >= first["host_bounds_ns"][1]
               and any(not _exact(row["fields"][key],value) for key,value in expected.items()) for row in complete):
            return {**base,"result":"FAIL","reason":"a later complete app read contradicts the confirmed data"}
        return {**base,"result":"PASS","witness":first}
    if complete and type(observed_until) is int and observed_until >= deadline:
        return {**base,"result":"FAIL","reason":"complete app reads differ from independently returned data"}
    return {**base,"reason":"no complete fresh app read follows the independent returned data"}


def grade_cf_sweep_read(events, before, on_action, after, *, original_model, baseline_event_index,
                        deadline_ns, input_target, event_end_index=None, observed_until_ns=None):
    model, end = _arguments(events,before,[on_action],original_model,baseline_event_index,deadline_ns,
                            input_target,event_end_index,observed_until_ns)
    proof, commands, writes, status, reason = _prepare(events,before,[on_action],after,model,baseline_event_index,
        deadline_ns,input_target,end,observed_until_ns,READ_CHECK)
    if status:
        return {**proof,"result":status,"reason":reason}
    write_index, write = writes[0]
    baseline_sequence = max(row["requested"]["globalTxSequence"] for row in proof["baseline_readback"]["readbacks"])
    returned, status, reason = _sweep_replies(events[:end],commands,write_index,_sweeps(model),proof["source_end_ns"],baseline_sequence)
    proof["sweep_readbacks"] = returned
    if status:
        return {**proof,"result":status,"reason":reason}
    queries = [(i,row) for i,row in commands if i > write_index and row.get("commandID") == 0x11]
    if queries or any(_is_response(row) for row in events[write_index+1:end]):
        user_bytes, status, reason = _returned(events,write_index,end,queries,proof["cf_enabled_user_bytes"],
            start_ns=write["hostMonotonicNs"],end_ns=proof["source_end_ns"])
        proof["optional_enabled_user_byte_readbacks"] = user_bytes
        if status:
            return {**proof,"result":status,"reason":reason}
    start = max(on_action["host_bounds_ns"][1],*(row["accepted"]["hostMonotonicNs"] for row in returned))
    app = _app(after,{"screen":"current_sweeps","current_sweeps":_sweeps(model)},start=start,
        deadline=deadline_ns,close=proof["source_end_ns"],observed_until=observed_until_ns,check=READ_CHECK)
    return {**proof,"result":app["result"],"app_readback":app,
            "reason":app.get("reason","owned CF write, independent full sweep read and fresh app table agree")}


def grade_cf_restore(events, before, on_action, restore_action, after, *, original_model,
                      baseline_event_index, deadline_ns, input_target, event_end_index=None, observed_until_ns=None):
    model, end = _arguments(events,before,[on_action,restore_action],original_model,baseline_event_index,deadline_ns,
                            input_target,event_end_index,observed_until_ns)
    proof, commands, writes, status, reason = _prepare(events,before,[on_action,restore_action],after,model,baseline_event_index,
        deadline_ns,input_target,end,observed_until_ns,RESTORE_CHECK)
    if status:
        return {**proof,"result":status,"reason":reason}
    index, write = writes[-1]
    queries = [(i,row) for i,row in commands if i > index and row.get("commandID") == 0x11]
    returned,status,reason = _returned(events,index,end,queries,model["userBytes"],
        start_ns=write["hostMonotonicNs"],end_ns=proof["source_end_ns"])
    proof.update(restored_user_byte_readbacks=returned,
                 sweeps_restoration_scope="unchanged complete model throughout; no invented post-OFF sweep query")
    if status:
        return {**proof,"result":status,"reason":reason}
    start = max(restore_action["host_bounds_ns"][1],*(row["accepted"]["hostMonotonicNs"] for row in returned))
    app = _app(after,{key:before["fields"][key] for key in MAIN_KEYS},start=start,deadline=deadline_ns,
        close=proof["source_end_ns"],observed_until=observed_until_ns,check=RESTORE_CHECK)
    return {**proof,"result":app["result"],"app_readback":app,
            "reason":app.get("reason","owned OFF write, independent original six bytes and fresh original main context agree")}
