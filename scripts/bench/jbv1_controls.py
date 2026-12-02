"""Offline evidence joins for JBV1 volume controls and continuous-alert ESP mute.

The existing bench owns input, capture, recovery and physical qualification.
These checks never send a command, infer a UI selector, or equate local BLE
notification acceptance with receipt by the detector proxy or Android app.
"""
from __future__ import annotations

from copy import deepcopy

from jbv1 import PACKAGE, _admit, _bounds, _same, display_feedback, grade_state

VOLUME_KEYS = ("mainVolume", "mutedVolume", "savedMainVolume", "savedMutedVolume")
CHANNEL_KEYS = {"main": "mainVolume", "muted": "mutedVolume"}


def _volume_model(model):
    if (not isinstance(model, dict) or not set(VOLUME_KEYS) <= model.keys()
            or any(type(model[key]) is not int or not 0 <= model[key] <= 9 for key in VOLUME_KEYS)):
        raise ValueError("controls need all four detector volumes as integers in 0..9")
    return deepcopy(model)


def current_volume_cases(baseline_model):
    """Cover each current-volume value once, restoring both original currents.

    Each next step is changed, including the first. Await actual readback before
    proceeding: ESP permits rapid queued writes to overwrite an earlier value.
    Saved values and all unrelated baseline model fields remain unchanged.
    """
    model, cases = _volume_model(baseline_model), []
    for channel, key in CHANNEL_KEYS.items():
        original = model[key]
        for offset in range(1, 11):
            value = (original + offset) % 10
            before = deepcopy(model)
            model[key] = value
            cases.append({"channel": channel, "value": value, "save": False,
                          "before_model": before, "expected_model": deepcopy(model)})
    return cases


def _packet(event, command=False):
    try:
        raw = bytes.fromhex(event.get("commandHex" if command else "payloadHex", ""))
    except (TypeError, ValueError):
        return None
    if (len(raw) < 6 or raw[0] != 0xAA or raw[-1] != 0xAB
            or len(raw) != raw[4] + 6):
        return None
    if command:
        valid = raw[1:3] == bytes.fromhex("DAE6") and raw[-2] == sum(raw[:-2]) % 256
    else:
        valid = ((raw[2] == 0xEA and len(raw) >= 7 and raw[-2] == sum(raw[:-2]) % 256)
                 or raw[2] == 0xE9)
    return raw if valid else None


def _command_valid(event, command_id, payload):
    raw = _packet(event, command=True)
    return (event.get("accepted") is True and type(event.get("commandID")) is int
            and event["commandID"] == command_id and raw is not None
            and raw[3] == command_id and raw[5:-2] == payload
            and event.get("payloadHex") == payload.hex().upper())


def _source(events, action, before_model, deadline_ns, check):
    """Admit the actual callback stream, including retirement without a clock."""
    base = {"check": check, "result": "INCOMPLETE", "action": action,
            "scope": "actual upstream callback and accepted packet evidence",
            "notification_acceptance_is_dut_ack": False, "physical_qualification": False}
    if (not isinstance(action, dict) or not _bounds(action.get("host_bounds_ns"))
            or type(deadline_ns) is not int or deadline_ns < action["host_bounds_ns"][1]):
        raise ValueError("controls need a bounded action and response deadline")
    start = action["host_bounds_ns"][0]
    indexed = [(index, event) for index, event in enumerate(events)
               if event.get("state") == "detector_command"]
    previous = [(index, event) for index, event in indexed
                if type(event.get("hostMonotonicNs")) is int and event["hostMonotonicNs"] < start]
    if not previous or not _same(previous[-1][1].get("modelState"), before_model):
        return base, [], "no actual preceding callback confirms the complete detector baseline"
    baseline_index, baseline = previous[-1]
    relevant = [(index, event) for index, event in indexed if index > baseline_index
                and (type(event.get("hostMonotonicNs")) is not int or event["hostMonotonicNs"] <= deadline_ns)]
    generation, sequence, when = baseline.get("transportGeneration"), baseline.get("commandSequence"), baseline["hostMonotonicNs"]
    if (type(generation) is not int or generation < 0 or type(sequence) is not int or sequence <= 0):
        return base, [], "baseline lacks its actual command/session identity"
    for _, event in relevant:
        now, seq = event.get("hostMonotonicNs"), event.get("commandSequence")
        if (type(now) is not int or now < start or now < when or type(seq) is not int or seq <= sequence
                or type(event.get("transportGeneration")) is not int or event["transportGeneration"] != generation):
            return base, [], "commands are unbound, reordered or from another upstream generation"
        when, sequence = now, seq
    # Unknown callback time cannot establish that retirement happened after the
    # declared response window. Observer/log-read time is not a callback clock.
    for event in events[baseline_index + 1:]:
        if event.get("state") == "session_transport" and event.get("active") is False:
            when = event.get("hostMonotonicNs")
            if type(when) is not int or when <= deadline_ns:
                return base, [], "upstream transport retired or became uncertain during the control"
    base.update(before_model=deepcopy(before_model), transport_generation=generation)
    return base, relevant, None


def _feedback(events, action, before_model, expected_model, write, deadline_ns, *, muted=None):
    baseline = display_feedback(events, after_ns=1, before_ns=action["host_bounds_ns"][0]-1)
    if (not baseline or baseline[-1]["main_volume"] != before_model["mainVolume"]
            or baseline[-1]["mute_volume"] != before_model["mutedVolume"]):
        return None, "INCOMPLETE", "no returned current-volume baseline before the control"
    previous_mute = baseline[-1]["muted"]
    if muted is not None and previous_mute is not (not muted):
        return None, "INCOMPLETE", "ESP mute needs returned opposite-state feedback before input"
    target_mute = previous_mute if muted is None else muted
    feedback = display_feedback(events, after_ns=write["hostMonotonicNs"], before_ns=deadline_ns)
    matches = [row for row in feedback if row["main_volume"] == expected_model["mainVolume"]
               and row["mute_volume"] == expected_model["mutedVolume"] and row["muted"] is target_mute]
    if not matches:
        return None, "INCOMPLETE", "no returned ID31 feedback confirms both current volumes and ESP mute state"
    first = matches[0]
    if any(row["main_volume"] != expected_model["mainVolume"] or row["mute_volume"] != expected_model["mutedVolume"]
           or row["muted"] is not target_mute for row in feedback
           if row["event"]["hostMonotonicNs"] >= first["event"]["hostMonotonicNs"]):
        return first, "FAIL", "later returned display feedback contradicts the confirmed control state"
    return first, None, None


def _volume_replies(events, commands, write_index, expected, deadline_ns):
    reads = [(index, event) for index, event in commands if index > write_index and event.get("commandID") in (0x37, 0x3C)]
    replies, missing, all_values = [], False, False
    observed = []
    # Validate every supplied volume response, including a later bad packet
    # after an initially good readback, or an unsolicited response.
    for index, event in enumerate(events[write_index+1:], write_index+1):
        if event.get("state") != "notification_accepted":
            continue
        now = event.get("hostMonotonicNs")
        if type(now) is int and now > deadline_ns:
            continue
        try:
            raw = bytes.fromhex(event.get("payloadHex", ""))
        except (TypeError, ValueError):
            if str(event.get("payloadHex", "")).upper().startswith(("AAD6EA38", "AAD6EA3D", "AAD6E938", "AAD6E93D")):
                return replies, "FAIL", "volume response is malformed", False
            continue
        if len(raw) < 4 or raw[3] not in (0x38, 0x3D):
            continue
        keys = VOLUME_KEYS if raw[3] == 0x3D else VOLUME_KEYS[:2]
        data = raw[5:-2] if raw[2] == 0xEA else raw[5:-1]
        if (event.get("characteristic") != "B2CE" or _packet(event) is None or raw[1] != 0xD6
                or len(data) != len(keys) or any(value > 9 for value in data)):
            return replies, "FAIL", "returned volume packet has an invalid header, range, length or checksum", False
        if type(now) is not int:
            return replies, "INCOMPLETE", "volume reply lacks its actual acceptance time", False
        values = dict(zip(keys, data))
        if any(values[key] != expected[key] for key in keys):
            return replies, "FAIL", "returned current or saved volume differs from the intended paired write", False
        observed.append((index, raw[3], {"event": event, "values": values}))
    for position, (index, read) in enumerate(reads):
        command_id = read["commandID"]
        if not _command_valid(read, command_id, b""):
            return replies, "FAIL", "volume query was rejected, malformed or addressed incorrectly", False
        end_index = next((i for i, row in reads[position+1:] if row["commandID"] == command_id), len(events))
        found = []
        for reply_index, reply_id, reply in observed:
            if not index < reply_index < end_index or reply_id != command_id + 1:
                continue
            if reply["event"]["hostMonotonicNs"] < read["hostMonotonicNs"]:
                return replies, "INCOMPLETE", "volume reply lacks an actual ordered acceptance time", False
            found.append({"request": read, **reply})
        if not found:
            missing = True
        replies.extend(found)
        all_values |= bool(found) and command_id == 0x3C
    if missing:
        return replies, "INCOMPLETE", "each actual volume query needs its own independently returned response", all_values
    return replies, None, None, all_values


def grade_volume_control(events, action, before_model, *, channel, value, deadline_ns,
                         save=False, require_saved_readback=None, require_volume_query=True):
    """Grade one changed paired write, current feedback and explicit readback.

    ``require_saved_readback=False`` permits 37/38 current-only coverage. The
    report then explicitly withholds independent saved-value wire coverage.
    ``require_volume_query=False`` admits the app's write/ID31 route without
    inventing a query it does not send; saved preservation is then model-only.
    SAVE is aux bit 2; reserved aux bits do not invalidate a real JBV1 write.
    """
    before = _volume_model(before_model)
    if (channel not in CHANNEL_KEYS or type(value) is not int or not 0 <= value <= 9
            or type(save) is not bool or type(require_volume_query) is not bool
            or (require_saved_readback is not None and type(require_saved_readback) is not bool)):
        raise ValueError("volume controls need a main/muted channel, value 0..9 and explicit boolean flags")
    if require_saved_readback is None:
        require_saved_readback = require_volume_query
    expected = deepcopy(before)
    expected[CHANNEL_KEYS[channel]] = value
    if save:
        expected.update(savedMainVolume=expected["mainVolume"], savedMutedVolume=expected["mutedVolume"])
    base, commands, problem = _source(events, action, before, deadline_ns, "jbv1_current_volume")
    base.update(channel=channel, value=value, save=save, expected_model=expected)
    if problem or expected == before:
        return {**base, "reason": problem or "volume control selected no changed state"}
    writes = [(index, event) for index, event in commands if event.get("commandID") == 0x39]
    if not writes:
        return {**base, "reason": "no actual paired volume write reached the detector"}
    for index, event in commands:
        if event.get("commandID") in (0x34, 0x35):
            return {**base, "result": "FAIL", "reason": "volume control unexpectedly issued an ESP mute command"}
        wanted = before if index < writes[0][0] else expected
        if not _same(event.get("modelState"), wanted):
            return {**base, "result": "FAIL", "reason": "control changed an unintended current, saved or unrelated detector value"}
    for _, write in writes:
        try:
            payload = bytes.fromhex(write.get("payloadHex", ""))
        except (ValueError, TypeError):
            payload = b""
        if (len(payload) != 3 or payload[:2] != bytes((expected["mainVolume"], expected["mutedVolume"]))
                or bool(payload[2] & 4) is not save or not _command_valid(write, 0x39, payload)):
            return {**base, "result": "FAIL", "reason": "paired write was rejected or has the wrong values, SAVE bit or framing"}
    first_index, write = writes[0]
    base["upstream_writes"] = [event for _, event in writes]
    feedback, status, reason = _feedback(events, action, before, expected, write, deadline_ns)
    if status:
        return {**base, "result": status, "reason": reason}
    replies, status, reason, saved_wire = _volume_replies(events, commands, first_index, expected, deadline_ns)
    if require_volume_query and not replies and status is None:
        status, reason = "INCOMPLETE", "no actual post-write volume query and independently returned response"
    base.update(returned_volume_feedback=feedback, volume_readbacks=replies,
                saved_values_independently_returned=saved_wire,
                saved_preservation_scope="returned all-volume values" if saved_wire else "unchanged detector model only")
    if status or (require_saved_readback and not saved_wire):
        return {**base, "result": status or "INCOMPLETE", "reason": reason or "37/38 cannot independently confirm saved volumes"}
    return {**base, "result": "PASS", "readback_ns": max([feedback["event"]["hostMonotonicNs"],
            *(reply["event"]["hostMonotonicNs"] for reply in replies)])}


def grade_volume_round_trip(before, action, events, after, *, channel, value, before_model,
                            deadline_ns, save=False, app_muted=None, require_saved_readback=None,
                            require_volume_query=True, observed_until_ns=None):
    """Add fresh volume-dialog evidence; preserve APP MUTED unless explicit."""
    proof = grade_volume_control(events, action, before_model, channel=channel, value=value,
        deadline_ns=deadline_ns, save=save, require_saved_readback=require_saved_readback,
        require_volume_query=require_volume_query)
    if proof["result"] != "PASS":
        return proof
    if (before.get("package") != PACKAGE or _admit([before], session_id=before.get("session_id"),
            boot_id=before.get("boot_id"), package=PACKAGE)
            or any(row.get("source_id") == before.get("source_id") and not _same(row, before) for row in after)
            or any(before.get(key) != action.get(key) for key in ("session_id", "boot_id"))
            or before["host_bounds_ns"][1] > action["host_bounds_ns"][0]
            or before.get("fields", {}).get("screen") != "volume"
            or {"screen", "app_muted", "main_volume", "mute_volume"} & before.get("field_errors", {}).keys()
            or type(before["fields"].get("app_muted")) is not bool
            or not _same(before["fields"].get("main_volume"), before_model["mainVolume"])
            or not _same(before["fields"].get("mute_volume"), before_model["mutedVolume"])):
        return {**proof, "result": "INCOMPLETE", "reason": "no complete same-session volume-dialog baseline before input"}
    if app_muted is not None and type(app_muted) is not bool:
        raise ValueError("APP MUTED target must be boolean or omitted")
    target_app_mute = before["fields"]["app_muted"] if app_muted is None else app_muted
    model = proof["expected_model"]
    readback = grade_state(after, {"screen": "volume", "main_volume": model["mainVolume"],
        "mute_volume": model["mutedVolume"], "app_muted": target_app_mute},
        session_id=before["session_id"], boot_id=before["boot_id"], package=PACKAGE,
        start_ns=max(proof["readback_ns"], action["host_bounds_ns"][1]), deadline_ns=deadline_ns,
        check="jbv1_current_volume", observed_until_ns=observed_until_ns)
    return {**proof, "result": readback["result"], "app_readback": readback,
            "reason": readback.get("reason", "actual paired write, returned volumes and fresh app dialog agree")}


def grade_soft_mute_control(events, action, before_model, *, muted, deadline_ns):
    """Grade 34/35 with continuous-alert feedback, separately from APP MUTED.

    Saved-state preservation is a detector-model observation here. The wire
    independently reports the current pair and ESP mute bit. This does not
    qualify automatic unmute on alert clearance, internal logic or disconnect.
    """
    before = _volume_model(before_model)
    if type(muted) is not bool:
        raise ValueError("ESP mute target must be boolean")
    base, commands, problem = _source(events, action, before, deadline_ns, "jbv1_esp_soft_mute")
    if problem:
        return {**base, "reason": problem}
    command_id = 0x34 if muted else 0x35
    writes = [event for _, event in commands if event.get("commandID") in (0x34, 0x35)]
    for _, event in commands:
        if not _same(event.get("modelState"), before) or event.get("commandID") == 0x39:
            return {**base, "result": "FAIL", "reason": "ESP mute unexpectedly changed volumes or unrelated detector state"}
    if not writes:
        return {**base, "reason": "no actual ESP mute command reached the detector; APP MUTED is separate"}
    if any(not _command_valid(event, command_id, b"") for event in writes):
        return {**base, "result": "FAIL", "reason": "ESP mute command is contradictory, rejected, malformed or addressed incorrectly"}
    feedback, status, reason = _feedback(events, action, before, before, writes[0], deadline_ns, muted=muted)
    return {**base, "result": status or "PASS", "reason": reason or "actual ESP command and returned mute bit agree",
            "muted": muted, "upstream_commands": writes, "returned_mute_feedback": feedback,
            "saved_preservation_scope": "unchanged detector model; no saved-value wire claim",
            "clearance_and_disconnect_qualified": False}
