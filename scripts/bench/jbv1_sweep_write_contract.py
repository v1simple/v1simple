"""Offline six-slot sweep-write proof for the fixed V4.1038 replay fixture.

Actual writes, accepted commit result, a fresh complete read and independent UI
are separate evidence. Catalog ownership and physical detector calibration are
outside this contract. No controller or device is opened here.
"""

from __future__ import annotations

import hashlib
import re
from copy import deepcopy

from behavior_state import Incomplete
from jbv1 import PACKAGE, _admit, _bounds, grade_state
from jbv1_controls import _command_valid, _packet
from jbv1_programming_contract import MUTATIONS, _exact, _fnv, _model, _native_input

CHECK = "jbv1_sweep_definition_write"
SLOTS = 6
SECTIONS = ((24000, 25000), (33000, 36000))
RELEVANT = {
    "detector_command",
    "notification_requested",
    "notification_accepted",
    "notification_delayed",
    "notification_dropped",
    "notification_skipped",
    "session_transport",
}


class _Mismatch(Exception):
    pass


def _table(value):
    if type(value) is not list or len(value) != SLOTS:
        raise ValueError("sweep write requires the complete six-slot fixture table")
    sections = set()
    for index, row in enumerate(value):
        if (
            type(row) is not dict
            or set(row) != {"index", "lowerMHz", "upperMHz"}
            or any(type(row[key]) is not int for key in row)
            or row["index"] != index
        ):
            raise ValueError("sweep slots need exact typed indices and edges")
        low, high = row["lowerMHz"], row["upperMHz"]
        if low == high == 0:
            continue
        section = next(
            (i for i, (a, b) in enumerate(SECTIONS) if a <= low < high <= b), None
        )
        if section is None:
            raise ValueError(
                "sweep edges are reversed, partial, or cross a fixed fixture section"
            )
        sections.add(section)
    if sections != {0, 1}:
        raise ValueError("the fixture requires at least one used K and Ka slot")
    return deepcopy(value)


def sweep_write_target(original_model, *, upper_mhz=34300):
    model = _model(original_model)
    table = _table(model["sweepDefinitions"])
    table[1]["upperMHz"] = upper_mhz
    _target(model, table)
    return table


def _target(model, table):
    before, table = _table(model["sweepDefinitions"]), _table(table)
    changed = [
        (i, field)
        for i in range(SLOTS)
        for field in ("lowerMHz", "upperMHz")
        if before[i][field] != table[i][field]
    ]
    if changed != [(1, "upperMHz")]:
        raise ValueError("this slice owns only the upper edge of Ka slot one")
    if not (
        33000 <= before[1]["lowerMHz"] < before[1]["upperMHz"] <= 36000
        and 33000 <= table[1]["lowerMHz"] < table[1]["upperMHz"] <= 36000
    ):
        raise ValueError("the selected owned edge must belong to the Ka section")
    return table


def _pid(row):
    value = row.get("payloadHex")
    if not isinstance(value, str):
        return None
    try:
        raw = bytes.fromhex(value)
        return raw[3] if len(raw) >= 4 else None
    except ValueError:
        match = re.match(r"^AA[0-9A-F]{4}([0-9A-F]{2})", value.upper())
        return int(match[1], 16) if match else None


def _queue_order(events, end, close):
    previous = {"notification_requested": (0, 0), "notification_accepted": (0, 0)}
    for row in events[:end]:
        state = row.get("state")
        if state not in previous:
            continue
        now, seq = row.get("hostMonotonicNs"), row.get("globalTxSequence")
        if type(now) is int and now > close:
            continue
        old_seq, old_time = previous[state]
        if (
            type(now) is not int
            or now < old_time
            or type(seq) is not int
            or seq <= old_seq
        ):
            raise Incomplete(
                "sweep notification identities or source clocks are missing, reused or reordered"
            )
        previous[state] = seq, now


def _commands(events, start, end, close):
    anchor = events[start]
    transports = [
        row for row in events[:start] if row.get("state") == "session_transport"
    ]
    if not transports or transports[-1].get("active") is not True:
        raise Incomplete("sweep baseline has no live original upstream owner")
    generation = anchor.get("transportGeneration")
    sequence, when = anchor.get("commandSequence"), anchor.get("hostMonotonicNs")
    if (
        type(generation) is not int
        or generation < 0
        or type(sequence) is not int
        or sequence <= 0
        or type(when) is not int
    ):
        raise Incomplete("sweep baseline has no actual callback/session identity")
    result = [(start, anchor)]
    for index in range(start + 1, end):
        row = events[index]
        if row.get("state") == "session_transport" and row.get("active") is not True:
            raise Incomplete("sweep upstream retired or became uncertain")
        if row.get("state") != "detector_command":
            continue
        now, seq = row.get("hostMonotonicNs"), row.get("commandSequence")
        if type(now) is int and now > close:
            continue
        if (
            type(now) is not int
            or now < when
            or type(seq) is not int
            or seq != sequence + 1
            or type(row.get("transportGeneration")) is not int
            or row["transportGeneration"] != generation
        ):
            raise Incomplete(
                "sweep command sequence, source clock or generation changed"
            )
        result.append((index, row))
        sequence, when = seq, now
    return result


def _replies(events, start, end, close, commands):
    """Join every relevant queued reply to its real query and accepted identity."""
    pending, accepted, seen = {}, [], set()
    for index in range(start + 1, end):
        row = events[index]
        pid = _pid(row)
        if pid not in {0x17, 0x20, 0x21, 0x65, 0x66} or row.get("state") not in {
            "notification_requested",
            "notification_accepted",
            "notification_delayed",
            "notification_dropped",
            "notification_skipped",
        }:
            continue
        now = row.get("hostMonotonicNs")
        if type(now) is not int:
            raise Incomplete("sweep reply lacks its actual source clock")
        if now > close:
            continue
        raw = _packet(row)
        width = 5 if pid == 0x17 else 1
        dest = 0xD8 if pid == 0x66 else 0xD6
        if (
            raw is None
            or len(raw) != width + 7
            or raw[1:4] != bytes((dest, 0xEA, pid))
            or row.get("characteristic") != "B2CE"
        ):
            raise _Mismatch(
                "sweep reply has invalid checksum, destination, source, width or characteristic"
            )
        data, seq = list(raw[5:-2]), row.get("globalTxSequence")
        if pid == 0x20 and data != [SLOTS - 1]:
            raise _Mismatch(
                "returned capacity does not identify the complete six-slot fixture"
            )
        if (
            type(seq) is not int
            or seq <= 0
            or row.get("stimulusSequence") is not None
            or row.get("emissionOrdinal") is not None
            or row.get("payloadSha256") != hashlib.sha256(raw).hexdigest()
            or row.get("payloadFnv1a32") != _fnv(raw)
        ):
            raise Incomplete("sweep reply lacks its original untagged queue identity")
        query_id = {0x17: 0x16, 0x20: 0x19, 0x21: 0x15}.get(pid)
        if pid == 0x65:
            if data != [0x19]:
                raise _Mismatch("an owned sweep request was not processed")
            query_id = 0x19
        if pid == 0x66:
            if data != [0x16]:
                raise Incomplete("Busy named an unexpected sweep request")
            query_id = 0x16
        state = row["state"]
        if state == "notification_requested":
            choices = [
                (i, q)
                for i, q in commands
                if i < index
                and q.get("commandID") == query_id
                and q["hostMonotonicNs"] <= now
            ]
            if pid == 0x21:
                choices = [
                    (i, q)
                    for i, q in choices
                    if len(bytes.fromhex(q.get("payloadHex", ""))) == 5
                    and bytes.fromhex(q["payloadHex"])[0] & 0x40
                ]
            if seq in pending or not choices:
                raise Incomplete(
                    "sweep reply has a reused identity or no earlier corresponding request"
                )
            pending[seq] = {
                "event_index": index,
                "query_index": choices[-1][0],
                "query": choices[-1][1],
                "requested": row,
                "packet_id": pid,
                "data": data,
            }
        else:
            old = pending.get(seq)
            if old is None or any(
                row.get(k) != old["requested"].get(k)
                for k in (
                    "payloadHex",
                    "payloadSha256",
                    "payloadFnv1a32",
                    "characteristic",
                )
            ):
                raise Incomplete(
                    "sweep reply has no matching queued bytes and identity"
                )
            if state == "notification_accepted":
                attempted = row.get("attemptedHostMonotonicNs")
                if (
                    seq in seen
                    or type(attempted) is not int
                    or not old["requested"]["hostMonotonicNs"] <= attempted <= now
                ):
                    raise Incomplete(
                        "sweep acceptance is duplicated or outside its actual queue clock"
                    )
                seen.add(seq)
                accepted.append({**old, "accepted": row, "event_index": index})
            elif state in {"notification_dropped", "notification_skipped"}:
                raise Incomplete("sweep reply was dropped or skipped")
    if set(pending) != seen:
        raise Incomplete(
            "a sweep reply has no acceptance in the original closed window"
        )
    for row in accepted:
        positive_id = {0x65: 0x20, 0x66: 0x17}.get(row["packet_id"])
        if positive_id is not None and not any(
            other["packet_id"] == positive_id
            and other["query_index"] > row["event_index"]
            for other in accepted
        ):
            raise Incomplete(
                "sweep rejection or Busy has no later real query and accepted readback"
            )
    return accepted


def _definitions(replies, query, table):
    rows = [
        row
        for row in replies
        if row["packet_id"] == 0x17 and row["query_index"] == query
    ]
    expected = {
        row["index"]: [
            0x80 | row["index"],
            row["upperMHz"] >> 8,
            row["upperMHz"] & 255,
            row["lowerMHz"] >> 8,
            row["lowerMHz"] & 255,
        ]
        for row in table
    }
    seen = set()
    for row in rows:
        slot = row["data"][0] & 0x3F
        if (
            slot in seen
            or slot != len(seen)
            or slot not in expected
            or row["data"] != expected[slot]
        ):
            raise _Mismatch(
                "returned sweep slot is duplicated, noncanonical or differs from its full intended edges"
            )
        seen.add(slot)
    if seen != set(range(SLOTS)):
        raise Incomplete(
            "fresh sweep query has no complete all-six-slot readback including disabled slots"
        )
    return rows


def find_sweep_baseline(events, original_model, *, before_ns, after_event_index=0):
    model = _model(original_model)
    table = _table(model["sweepDefinitions"])
    if (
        type(before_ns) is not int
        or before_ns <= 0
        or type(after_event_index) is not int
        or not 0 <= after_event_index < len(events)
    ):
        raise ValueError(
            "sweep baseline needs its original positive clock and source boundary"
        )
    queries = [
        (i, row)
        for i, row in enumerate(events)
        if i >= after_event_index
        and row.get("state") == "detector_command"
        and row.get("commandID") == 0x16
        and type(row.get("hostMonotonicNs")) is int
        and row["hostMonotonicNs"] < before_ns
    ]
    if not queries:
        raise Incomplete("no independent sweep-definition baseline query")
    read_index = queries[-1][0]
    maximum = [
        (i, row)
        for i, row in enumerate(events)
        if after_event_index <= i < read_index
        and row.get("state") == "detector_command"
        and row.get("commandID") == 0x19
    ]
    if not maximum:
        raise Incomplete(
            "no fresh maximum-index request before the complete baseline read"
        )
    start = maximum[0][0]
    end = max(
        i + 1
        for i, row in enumerate(events)
        if type(row.get("hostMonotonicNs")) is int
        and row["hostMonotonicNs"] < before_ns
    )
    commands = _commands(events, start, end, before_ns - 1)
    for _, row in commands:
        if (
            not _exact(row.get("modelState"), model)
            or row.get("commandID") in MUTATIONS | {0x13}
            or row.get("commandID") in {0x16, 0x19, 0x22, 0x41, 0x42}
            and not _command_valid(row, row["commandID"], b"")
        ):
            raise Incomplete(
                "sweep baseline changed the model or contains an invalid query"
            )
    _queue_order(events, end, before_ns - 1)
    replies = _replies(events, start, end, before_ns - 1, commands)
    maximum_replies = [
        row
        for row in replies
        if row["packet_id"] == 0x20 and row["event_index"] < read_index
    ]
    if not maximum_replies or any(
        row["data"] != [SLOTS - 1] for row in maximum_replies
    ):
        raise Incomplete(
            "fresh returned capacity does not identify all six available slots"
        )
    for row in replies:
        if row["packet_id"] == 0x65 and not any(
            v["query_index"] > row["event_index"] for v in maximum_replies
        ):
            raise Incomplete(
                "rejected maximum-index request has no later real retry and accepted capacity"
            )
    for query_index in {
        row["query_index"] for row in replies if row["packet_id"] == 0x17
    }:
        _definitions(replies, query_index, table)
    definitions = _definitions(replies, read_index, table)
    return {
        "baseline_event_index": start,
        "definition_query_index": read_index,
        "transport_generation": events[start]["transportGeneration"],
        "original_model": model,
        "maximum_readbacks": maximum_replies,
        "definition_readbacks": definitions,
        "sections_scope": "fixed two-section replay capability; no invented fresh 22 request",
    }


def grade_sweep_write(
    events,
    before,
    action,
    after,
    *,
    original_model,
    expected_sweeps,
    baseline_event_index,
    deadline_ns,
    input_target,
    event_end_index=None,
    observed_until_ns=None,
    index_flag=0,
):
    if type(index_flag) is not int or index_flag not in (0, 0x80):
        raise ValueError(
            "sweep sender index_flag must be the explicit historical 0 or installed SDK 0x80 variant"
        )
    model = _model(original_model)
    target = _target(model, expected_sweeps)
    if (
        not isinstance(before, dict)
        or not isinstance(action, dict)
        or not _bounds(action.get("host_bounds_ns"))
        or type(deadline_ns) is not int
        or deadline_ns < action["host_bounds_ns"][1]
        or type(baseline_event_index) is not int
        or not isinstance(input_target, dict)
        or input_target.get("package") != PACKAGE
        or type(observed_until_ns) is not int
    ):
        raise ValueError(
            "sweep proof needs an actual input, baseline, close time, deadline and native target"
        )
    end = len(events) if event_end_index is None else event_end_index
    close = min(deadline_ns, observed_until_ns)
    if (
        type(end) is not int
        or not 0 <= baseline_event_index < end <= len(events)
        or close < action["host_bounds_ns"][1]
    ):
        raise ValueError(
            "sweep proof needs its immutable exclusive source prefix and original deadline"
        )
    proof = {
        "check": CHECK,
        "result": "INCOMPLETE",
        "baseline_event_index": baseline_event_index,
        "event_end_index": end,
        "source_end_ns": close,
        "expected_sweeps": target,
        "index_flag": index_flag,
        "app_catalog_preservation_qualified": False,
        "physical_detector_calibration_qualified": False,
        "notification_acceptance_is_app_ack": False,
    }
    try:
        identity = {
            "session_id": before.get("session_id"),
            "boot_id": before.get("boot_id"),
            "package": PACKAGE,
        }
        for row in after:
            if "current_sweeps" in row.get("fields", {}):
                try:
                    _table(row["fields"]["current_sweeps"])
                except ValueError as exc:
                    raise Incomplete(
                        "app sweep table is incomplete or lacks typed original slot values"
                    ) from exc
        if (
            _admit([before], **identity)
            or _admit(after, **identity)
            or any(
                row.get("source_id") == before.get("source_id")
                and not _exact(row, before)
                for row in after
            )
            or before.get("observation_backend") != "observer"
            or not re.fullmatch(r"[a-f0-9]{64}", before.get("observer_apk_sha256", ""))
            or any(
                row.get("observation_backend") != "observer"
                or row.get("observer_apk_sha256") != before["observer_apk_sha256"]
                for row in after
            )
            or before["host_bounds_ns"][1] > action["host_bounds_ns"][0]
            or before.get("fields", {}).get("screen") != "v1"
            or before["fields"].get("connected") is not True
            or before["fields"].get("device_generation") != "GN2"
            or any(
                not isinstance(before["fields"].get(key), str)
                or not before["fields"][key]
                for key in ("app_info", "programming_profile_label")
            )
            or {
                "screen",
                "connected",
                "device_generation",
                "app_info",
                "programming_profile_label",
            }
            & before.get("field_errors", {}).keys()
            or _native_input(before, action, after, input_target) is None
        ):
            raise Incomplete(
                "sweep input lacks its independent live app baseline and admitted native source"
            )
        stops = [i for i, row in enumerate(events) if row.get("state") == "stopping"]
        history_end = len(events)
        if stops:
            if (
                len(stops) != 1
                or stops[0] < end
                or events[-1].get("state") != "stopped"
                or events[stops[0]].get("sessionTransportActive") is not True
                or any(
                    row.get("state")
                    in {
                        "detector_command",
                        "notification_requested",
                        "notification_accepted",
                    }
                    for row in events[stops[0] + 1 :]
                )
            ):
                raise Incomplete(
                    "sweep final source has no unique active graceful stop boundary"
                )
            history_end = stops[0]
        if any(
            row.get("state") in RELEVANT
            and (
                type(row.get("hostMonotonicNs")) is not int
                or row["hostMonotonicNs"] <= close
            )
            for row in events[end:history_end]
        ):
            raise Incomplete(
                "closed source prefix omits an already observed or unclocked callback"
            )
        baseline = find_sweep_baseline(
            events[:end],
            model,
            before_ns=before["host_bounds_ns"][0],
            after_event_index=baseline_event_index,
        )
        if baseline["baseline_event_index"] != baseline_event_index:
            raise Incomplete(
                "sweep write changed its independent original readback anchor"
            )
        commands = _commands(events, baseline_event_index, end, close)
        _queue_order(events, end, close)
        writes = [(i, row) for i, row in commands if row.get("commandID") == 0x15]
        if len(writes) != SLOTS:
            raise Incomplete(
                "owned sweep input lacks exactly one complete six-slot write batch"
            )
        commit_index = writes[-1][0]
        for index, row in commands:
            expected = (
                model if index < commit_index else {**model, "sweepDefinitions": target}
            )
            if not _exact(row.get("modelState"), expected):
                raise _Mismatch(
                    "sweep staging/commit changed the wrong table or an unowned model field"
                )
            if row.get("commandID") == 0x15:
                position = next(k for k, (i, _) in enumerate(writes) if i == index)
                value = target[position]
                try:
                    data = bytes.fromhex(row.get("payloadHex", ""))
                except (ValueError, TypeError):
                    raise _Mismatch("sweep write payload is malformed") from None
                if (
                    len(data) != 5
                    # This case pins the SDK's literal canonical batch; it does
                    # not qualify other senders' reserved-bit combinations.
                    or data[0]
                    != index_flag | position | (0x40 if position == SLOTS - 1 else 0)
                    or list(data[1:])
                    != [
                        value["upperMHz"] >> 8,
                        value["upperMHz"] & 255,
                        value["lowerMHz"] >> 8,
                        value["lowerMHz"] & 255,
                    ]
                    or row["hostMonotonicNs"] < action["host_bounds_ns"][0]
                    or not _command_valid(row, 0x15, data)
                ):
                    raise _Mismatch(
                        "sweep batch is rejected, reordered, duplicated, incomplete or commits before its final slot"
                    )
            elif row.get("commandID") in MUTATIONS | {0x13}:
                raise _Mismatch("sweep write changed an unowned detector control")
            elif row.get("commandID") in {
                0x16,
                0x19,
                0x22,
                0x41,
                0x42,
            } and not _command_valid(row, row["commandID"], b""):
                raise _Mismatch(
                    "sweep query or stream lifecycle command is malformed or rejected"
                )
        replies = _replies(events, baseline_event_index, end, close, commands)
        commits = [row for row in replies if row["packet_id"] == 0x21]
        if len(commits) != 1 or commits[0]["query_index"] != commit_index:
            raise Incomplete("sweep commit has no unique matching accepted result")
        if commits[0]["data"] != [0]:
            raise _Mismatch("detector rejected the sweep commit")
        queries = [
            (i, q)
            for i, q in commands
            if i > commit_index and q.get("commandID") == 0x16
        ]
        if not queries:
            raise Incomplete(
                "sweep commit has no subsequent independent definitions query"
            )
        for query_index in {
            row["query_index"]
            for row in replies
            if row["packet_id"] == 0x17 and row["query_index"] < commit_index
        }:
            _definitions(replies, query_index, model["sweepDefinitions"])
        readbacks = []
        for index, query in queries:
            if (
                index <= commits[0]["event_index"]
                or query["hostMonotonicNs"] < commits[0]["accepted"]["hostMonotonicNs"]
            ):
                raise Incomplete(
                    "fresh definitions were requested before the accepted commit result"
                )
            readbacks.extend(_definitions(replies, index, target))
        # All later definitions in the epoch must belong to these actual reads;
        # the original baseline cannot supply a post-write UI proof.
        if any(
            row["packet_id"] == 0x17
            and row["event_index"] > commit_index
            and row["query_index"] not in {i for i, _ in queries}
            for row in replies
        ):
            raise Incomplete("late sweep definitions belong to an earlier query")
        start = max(
            action["host_bounds_ns"][1],
            *(row["accepted"]["hostMonotonicNs"] for row in readbacks),
        )
        app = grade_state(
            after,
            {"screen": "current_sweeps", "current_sweeps": target},
            **identity,
            start_ns=start,
            deadline_ns=close,
            check=CHECK,
            observed_until_ns=close,
        )
        proof.update(
            result=app["result"],
            baseline=baseline,
            upstream_writes=[row for _, row in writes],
            commit_result=commits[0],
            sweep_readbacks=readbacks,
            app_readback=app,
        )
        if app.get("reason"):
            proof["reason"] = app["reason"]
        return proof
    except _Mismatch as exc:
        return {**proof, "result": "FAIL", "reason": str(exc)}
    except Incomplete as exc:
        return {**proof, "reason": str(exc)}
