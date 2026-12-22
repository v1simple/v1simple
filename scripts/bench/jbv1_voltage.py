"""Independent connector-voltage observations for the fixed detector fixture."""
from __future__ import annotations

import re

from behavior_state import Incomplete

PACKAGE = "com.johnboysoftware.jbv1"
EXPECTED_VOLTS = "13.8"
REQUEST_HEX = "AADAE66201CDAB"


def read_voltage_field(snapshot):
    """Read the V1 widget, excluding the separate Android battery widget."""
    nodes = [node for node in snapshot.nodes
             if node.package == PACKAGE and node.resource_id == PACKAGE + ":id/tvBattery"]
    if len(nodes) > 1:
        raise Incomplete("JBV1 V1-voltage field is ambiguous")
    if not nodes:
        return {"v1_voltage_visible": False, "v1_voltage": None, "v1_voltage_text": None}
    text = nodes[0].text
    match = re.fullmatch(r"([0-9]{1,3})\.([0-9])V", text)
    visible = nodes[0].visible is True
    value = f"{int(match[1])}.{match[2]}" if match and visible else None
    return {"v1_voltage_visible": visible, "v1_voltage": value, "v1_voltage_text": text}


def _response(event):
    if event.get("state") != "notification_accepted":
        return None
    try:
        raw = bytes.fromhex(event.get("payloadHex", ""))
    except (TypeError, ValueError):
        return {"event": event, "valid": False, "volts": None}
    if len(raw) < 4:
        return {"event": event, "valid": False, "volts": None}
    if raw[3] != 0x63:
        return None
    valid = (event.get("characteristic") == "B2CE" and len(raw) == 9 and raw[:5] == bytes.fromhex("AAD6EA6303")
             and raw[-1] == 0xAB and raw[-2] == sum(raw[:-2]) % 256)
    return {"event": event, "valid": valid, "volts": f"{raw[5]}.{raw[6]}" if valid else None}


def grade_voltage_round_trip(events, observations):
    """Require a fresh empty V1 widget, actual query/reply and changed UI.

    The fixture is deliberately fixed at 13.8 V. Stack acceptance remains a
    host transport observation, and accessibility visibility is not scanout.
    An already-populated widget cannot independently confirm a cached value.
    """
    from jbv1 import _admit, _same

    result = {"check": "jbv1_voltage", "result": "INCOMPLETE", "expected_volts": EXPECTED_VOLTS,
              "scope": "synthetic V1 connector voltage; qualified visible app widget",
              "notification_acceptance_is_dut_ack": False, "android_scanout_qualified": False}
    if not observations:
        return {**result, "reason": "no original app observations"}
    first = observations[0]
    problem = _admit(observations, session_id=first.get("session_id"), boot_id=first.get("boot_id"), package=PACKAGE)
    if problem:
        return {**result, "reason": problem}
    horizon = observations[-1]["host_bounds_ns"][1]
    requests = [(index, event) for index, event in enumerate(events)
                if event.get("state") == "detector_command" and event.get("commandID") == 0x62]
    if not requests:
        return {**result, "reason": "the app supplied no actual upstream voltage query"}
    failures, source_failures, matches_by_query = [], [], []

    def source_failure(reason):
        failures.append(reason)
        source_failures.append(reason)

    responses = [(index, parsed) for index, event in enumerate(events)
                 if index > requests[0][0] and (parsed := _response(event)) is not None]
    for _, reply in responses:
        if not reply["valid"] or reply["volts"] != EXPECTED_VOLTS:
            return {**result, "result": "FAIL", "reason": "returned voltage packet is malformed or has the wrong value",
                    "returned_voltage": reply}
        if type(reply["event"].get("hostMonotonicNs")) is not int or reply["event"]["hostMonotonicNs"] <= 0:
            source_failure("voltage response lacks its actual acceptance time")
    source_end = max([horizon, *(reply["event"]["hostMonotonicNs"] for _, reply in responses
                                if type(reply["event"].get("hostMonotonicNs")) is int)])
    generations = {request.get("transportGeneration") for _, request in requests
                   if type(request.get("transportGeneration")) is int}
    if len(generations) != 1:
        source_failure("voltage query cohort changed upstream transport generation")
    generation = next(iter(generations), None)
    for event in events[requests[0][0]:]:
        if (event.get("state") == "detector_command"
                and (type(event.get("transportGeneration")) is not int or event["transportGeneration"] != generation)):
            source_failure("voltage cohort changed upstream transport generation before its readback")
        if event.get("state") == "session_transport" and event.get("active") is False:
            when = event.get("hostMonotonicNs")
            # A late log-read timestamp cannot establish that retirement happened
            # after the widget witness. Unknown callback time remains uncertain.
            if type(when) is not int or when <= source_end:
                source_failure("transport retired or became uncertain before the voltage readback")

    for position, (index, request) in enumerate(requests):
        when = request.get("hostMonotonicNs")
        if (type(request.get("commandID")) is not int or request.get("accepted") is not True or request.get("payloadHex") != ""
                or request.get("commandHex") != REQUEST_HEX):
            return {**result, "result": "FAIL", "reason": "voltage query is rejected, malformed or addressed incorrectly",
                    "upstream_query": request}
        if (type(when) is not int or when <= 0 or type(request.get("commandSequence")) is not int
                or request["commandSequence"] <= 0 or type(request.get("transportGeneration")) is not int
                or request["transportGeneration"] < 0):
            source_failure("query lacks an actual command/session/time identity")
            continue
        previous = [event for event in events[:index] if event.get("state") == "detector_command"]
        if not previous or not isinstance(previous[-1].get("modelState"), dict) or not request.get("modelState"):
            source_failure("query lacks independent preceding detector state")
            continue
        if previous[-1].get("transportGeneration") != request["transportGeneration"]:
            source_failure("query changed upstream transport generation")
            continue
        if (type(previous[-1].get("commandSequence")) is not int
                or previous[-1]["commandSequence"] >= request["commandSequence"]
                or type(previous[-1].get("hostMonotonicNs")) is not int
                or previous[-1]["hostMonotonicNs"] > when):
            source_failure("query is not ordered after its preceding detector state")
            continue
        if not _same(previous[-1]["modelState"], request["modelState"]):
            return {**result, "result": "FAIL", "reason": "read-only voltage query changed detector state",
                    "before_model": previous[-1]["modelState"], "upstream_query": request}
        end = requests[position+1][1].get("hostMonotonicNs") if position+1 < len(requests) else max(source_end+1, when+1)
        if type(end) is not int or end <= when:
            source_failure("query has no increasing response window")
            continue
        next_index = requests[position+1][0] if position+1 < len(requests) else len(events)
        replies = [(i, parsed) for i, parsed in responses if index < i < next_index
                   and type(parsed["event"].get("hostMonotonicNs")) is int
                   and when <= parsed["event"]["hostMonotonicNs"] < end]
        if not replies:
            source_failure("query has no independently accepted voltage response")
            continue
        for _, reply in replies:
            if not reply["valid"] or reply["volts"] != EXPECTED_VOLTS:
                return {**result, "result": "FAIL", "reason": "returned voltage packet is malformed or has the wrong value",
                        "upstream_query": request, "returned_voltage": reply}
        reply_index, reply = replies[0]
        # Lifecycle rows may acquire their observer timestamp much later than
        # callbacks. Their lexical position still retires this request/reply.
        if any(event.get("state") == "session_transport" and event.get("active") is False
               for event in events[index:reply_index+1]):
            source_failure("transport retired between voltage query and response")
            continue
        baseline_rows = [row for row in observations if row["host_bounds_ns"][1] <= when
                         and row["fields"].get("screen") == "v1"]
        if (not baseline_rows or baseline_rows[-1]["fields"].get("v1_voltage_text") != ""
                or baseline_rows[-1]["fields"].get("v1_voltage") is not None
                or type(baseline_rows[-1]["fields"].get("v1_voltage_visible")) is not bool
                or {"v1_voltage", "v1_voltage_visible", "v1_voltage_text"} & baseline_rows[-1].get("field_errors", {}).keys()
                or (position and baseline_rows[-1]["host_bounds_ns"][1] < requests[position-1][1]["hostMonotonicNs"])):
            failures.append("no fresh empty V1-screen voltage baseline before this query")
            continue
        # Repeated replies report the same fixed value. UI navigation may hide
        # the widget across a polling interval, so a changed readback can follow
        # a later identical reply. Every observed query/reply is still checked.
        after = [row for row in observations
                 if reply["event"]["hostMonotonicNs"] <= row["host_bounds_ns"][0]
                 and row["host_bounds_ns"][1] <= horizon and row["fields"].get("connected") is True
                 and row["fields"].get("screen") == "v1" and row["fields"].get("v1_voltage_visible") is True]
        wrong = [row for row in after if row["fields"].get("v1_voltage") not in (None, EXPECTED_VOLTS)]
        if wrong:
            return {**result, "result": "FAIL", "reason": "fresh V1 voltage widget disagrees with returned packet",
                    "wrong_app_observations": wrong, "returned_voltage": reply}
        matches = [row for row in after if row["fields"].get("v1_voltage") == EXPECTED_VOLTS
                   and row["fields"].get("v1_voltage_text") == EXPECTED_VOLTS+"V"
                   and not {"v1_voltage", "v1_voltage_visible", "v1_voltage_text"} & row.get("field_errors", {}).keys()]
        if matches:
            matches_by_query.append({**result, "result": "PASS", "upstream_query": request, "returned_voltage": reply,
                "empty_baseline": baseline_rows[-1], "app_witness": matches[-1], "detector_state_unchanged": True})
        else:
            failures.append("no fresh visible app readback wholly after voltage feedback")
    if matches_by_query and not source_failures:
        return {**matches_by_query[0], "verified_query_count": len(requests), "observation_window_end_ns": horizon,
                "readback_scope": "fixed-value query cohort after an observed empty V1 widget"}
    return {**result, "reason": "; ".join(dict.fromkeys(failures))}
