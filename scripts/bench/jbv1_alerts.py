"""Settled X/K/Laser observations through the existing preserving bench.

This selected case authors single alerts. It does not change app preferences or
detector settings. Laser has a positive text label, never an invented numeric
frequency. Physical Laser frames are retained but their primary is unqualified.
"""
from __future__ import annotations

from copy import deepcopy
from contextvars import ContextVar
from contextlib import contextmanager
from functools import wraps
import base64
import hashlib
import json
from pathlib import Path
import re
import time
from types import SimpleNamespace

from android import (AndroidControlError, AndroidDevice, AndroidError, AndroidForegroundChangedBeforeControl,
                     AndroidObservationDeadline, OBSERVER_VERSION, parse_ui)
from behavior_state import Incomplete, atomic_json
from jbv1 import (SELECTED_APP_BUILD, Jbv1Driver, PACKAGE, RECOVERY_FILE, SUPPORTED_VERSION as SUPPORTED_VERSION, _admit, _bounds,
                  _disconnected_main, _identity, _prepare_awake, _pump, _require_pass, close_returned_main, wait_for_main,
                  _selector, _timing_primary_idle, _wait_app, observe_jbv1_primary,
                  read_v1_fields)
from jbv1_controls import _command_valid, _packet
from jbv1_location import FIXED_STATIONARY, GPS_FIXTURE
from jbv1_profiles import load_detector_model
from jbv1_programming_contract import MUTATIONS, _exact, _native_input, find_user_bytes_baseline

NS = 1_000_000_000
SILENT_RIDE = ContextVar("jbv1_installed_silent_ride", default=False)
CASES = (("x", 10525, 6, 0x08, 0xC1), ("k", 24199, 6, 0x04, 0xB3),
         ("laser", 0, 8, 0x01, 0xFF))
POLICY_CASES = (CASES[0], ("k", 24075, 6, 0x04, 0xB3), CASES[2])
ALERT_CASES = ContextVar("jbv1_alert_cases", default=CASES)
STAGES = (("before_phone", 0), ("connected_clear", 0), ("x_live", 1),
          ("x_clear", 2), ("k_live", 3), ("k_clear", 4),
          ("laser_live", 5), ("final_clear", 6))
CHECKS = ("jbv1_alert_source", "jbv1_alert_android", "jbv1_alert_visual",
          "jbv1_alert_topology", "jbv1_alert_model_return", "jbv1_android_restoration")
PROOF_FILE = "alerts.json"
FIXTURE_SUITE = "jbv1-alerts"
RECOVERY_MARKER = "jbv1-alerts-recovery.json"
SCOPE = "settled single X/K/Laser native identity; X/K physical primary; full physical proxy rune; no physical Laser primary, RF, audio or latency claim"
CONNECT = _selector("btConnect", text="Connect", clickable=True)
CONNECTED = {"screen": "v1", "connected": True, "mode": "L"}
CLEAR_SCOPE = "positive primary idle label and captured unique empty priority widget; retained table history remains observable"
NON_TARGET_VERSION_DESTINATIONS = {0:"Concealed/Tech Display",1:"Remote Audio",2:"SAVVY",
    3:"Third-party 1",4:"Third-party 2",5:"Third-party 3",6:"V1connection",7:"Reserved"}


RECIPE_OVERRIDE = ContextVar("jbv1_alert_recipe", default=None)


def recipe_value(name, default):
    selected = RECIPE_OVERRIDE.get()
    return selected.get(name, default) if selected is not None else default


@contextmanager
def recipe_override(values):
    """Bind one recipe to this operation and its copied execution context."""
    selected = dict(RECIPE_OVERRIDE.get() or {})
    selected.update(values)
    token = RECIPE_OVERRIDE.set(selected)
    try:
        yield
    finally:
        RECIPE_OVERRIDE.reset(token)


def _recipe_hook(function):
    @wraps(function)
    def dispatch(*args, **kwargs):
        return recipe_value(function.__name__, function)(*args, **kwargs)
    return dispatch


@_recipe_hook
def alert_scenario():
    samples = []
    for phase in range(7):
        active = phase in (1, 3, 5)
        band, frequency, bars, _, _ = ALERT_CASES.get()[(phase-1)//2] if active else ("laser", 0, 0, 1, 0)
        for tick in range(360):
            row = {"offsetSeconds": (phase*360+tick)/3, "strength": bars,
                   "direction": "FRONT", "muteState": "off", "active": active,
                   "band": band, "phaseIndex": phase}
            if frequency:
                row["frequencyGHz"] = frequency/1000
            samples.append(row)
    # The external parser uses this zero for Laser; a sample GHz zero alone
    # would fall back to the top-level frequency instead of overriding it.
    return {"band": "laser", "frequencyMHz": 0, "samples": samples}


@_recipe_hook
def read_alert_fields(snapshot):
    try:
        return _read_alert_fields(snapshot)
    except Incomplete as exc:
        # The existing driver will still retain this real XML capture. An
        # ambiguous semantic projection supplies no connected/idle/alert claim.
        return {"screen":"v1" if snapshot.foreground_activity == PACKAGE+"/.V1Screen" else "other",
                "native_projection_error":str(exc)}


def _read_alert_fields(snapshot):
    fields = read_v1_fields(snapshot)
    if (snapshot.foreground_activity != PACKAGE+"/.V1Screen"
            or fields.get("connected") is not True or fields.get("screen") != "v1"):
        return fields
    def one(name, *, visible=True):
        rows = [node for node in snapshot.nodes if _selector(name, visible=visible).matches(node)]
        if len(rows) > 1:
            raise Incomplete("broader alert field is ambiguous: "+name)
        return rows[0] if rows else None
    frequency, band = one("tvPriorityFrequency"), one("tvPriorityBand")
    fields["priority_frequency_text"] = frequency.text if frequency else None
    fields["priority_band_text"] = band.text if band else None
    profile = one("tvProfileSweeps")
    fields["profile_label"] = profile.text if profile else None
    if frequency and band and frequency.text == band.text == "LASER":
        fields.update(has_alert=True, band="laser", frequency=None, primary_label="LASER",
                      frequency_kind="positive_laser_label")
    elif (ALERT_CASES.get() == POLICY_CASES and not SILENT_RIDE.get() and frequency and band
            and band.text == "Learning" and fields.get("counter") == "1"):
        # The app replaces the band caption while learning a location. The
        # visible priority frequency still identifies either modeled radar band.
        radar_bands = {f"{mhz/1000:.3f}": name for name, mhz, *_ in POLICY_CASES if mhz}
        if frequency.text in radar_bands:
            fields.update(has_alert=True, band=radar_bands[frequency.text], frequency=frequency.text,
                          primary_label=frequency.text, frequency_kind="numeric_radar",
                          band_evidence="visible priority frequency during Learning")
    elif fields.get("frequency") is not None:
        fields.update(primary_label=fields["frequency"], frequency_kind="numeric_radar")
    fields.update(_timing_primary_idle(snapshot.nodes, fields))
    if SILENT_RIDE.get() or FIXED_STATIONARY.get():
        speed = one("tvSpeed")
        fields["stationary_speed"] = speed.text if speed else None
    if SILENT_RIDE.get():
        from jbv1_silent_ride import muted_rows
        fields.update(muted_rows(snapshot, k_mhz=ALERT_CASES.get()[1][1]))
    fields["clear_semantics"] = CLEAR_SCOPE
    return fields


def load_alert_model(value, *, expected_sha256=None):
    fixture = load_detector_model(value,expected_sha256=expected_sha256)
    seed = fixture["model"]
    if any(seed[key] != target for key,target in (("mainVolume",4),("mutedVolume",0),("savedMainVolume",4),("savedMutedVolume",0))):
        raise Incomplete("selected broader fixture requires original L/7F/current and saved 4/0")
    return fixture


@_recipe_hook
def phase_expected(index):
    if type(index) is not int or not 0 <= index <= 6:
        raise ValueError("alert phase must be 0..6")
    base = {"screen":"v1", "connected":True, "mode":"L"}
    if index not in (1, 3, 5):
        return {**base, "primary_idle_observed":True, "primary_idle_label":"L"}
    band, frequency, _, _, _ = ALERT_CASES.get()[(index-1)//2]
    if FIXED_STATIONARY.get():
        base["stationary_speed"] = "0"
    if SILENT_RIDE.get():
        return {**base, "counter": "1", "stationary_speed": "0", "silent_ride_" + band: True}
    return {**base, "has_alert":True, "band":band, "counter":"1",
            "frequency":f"{frequency/1000:.3f}" if frequency else None,
            "primary_label":f"{frequency/1000:.3f}" if frequency else "LASER",
            "frequency_kind":"numeric_radar" if frequency else "positive_laser_label"}


@_recipe_hook
def grade_android_phase(records, index, *, start_ns, deadline_ns, observed_until_ns=None):
    expected = phase_expected(index)
    report = {"result":"INCOMPLETE", "phase_index":index, "expected":expected,
              "window_ns":[start_ns,deadline_ns], "clear_semantics":CLEAR_SCOPE,
              "finding_kind":"configuration_or_unqualified_UI", "android_scanout_qualified":False}
    if not records or not _bounds([start_ns,deadline_ns]):
        return {**report,"reason":"no bounded native app observations"}
    first = records[0]
    problem = _admit(records,session_id=first.get("session_id"),boot_id=first.get("boot_id"),package=PACKAGE)
    if problem:
        return {**report,"reason":problem}
    horizon = min(deadline_ns,observed_until_ns) if type(observed_until_ns) is int else deadline_ns
    if observed_until_ns is not None and type(observed_until_ns) is not int:
        return {**report,"reason":"actual native closure clock is invalid"}
    eligible = [row for row in records if row["host_bounds_ns"][0] >= start_ns
                and row["host_bounds_ns"][1] <= horizon]
    matches = [row for row in eligible if expected.keys() <= row["fields"].keys()
               and all(_exact(row["fields"][key],value) for key,value in expected.items())
               and not expected.keys() & row.get("field_errors",{}).keys()]
    if matches:
        return {**report,"result":"PASS","finding_kind":None,"witness":matches[0]}
    policy = [row for row in eligible if row["fields"].get("has_alert") is True
              and row["fields"].get("table_frequencies")]
    return {**report,"reason":"no positive fresh primary matched; app filtering/history/UI scope remains unqualified",
            "policy_or_history_sources":[row["source_id"] for row in policy],
            "observed_sources":[row["source_id"] for row in eligible],
            "observed_until_ns":observed_until_ns}


def _frame(pid, payload):
    raw = bytes((0xAA,0xD8,0xEA,pid,len(payload)+1))+bytes(payload)
    return raw+bytes((sum(raw)%256,0xAB))


@_recipe_hook
def phase_packets(index, *, muted=False):
    if index in (1,3,5):
        _, frequency, bars, mask, raw_strength = ALERT_CASES.get()[(index-1)//2]
        table = [0x11,frequency>>8,frequency&255,raw_strength,0,0x20|mask,0x80]
        display = [6,6,(1<<bars)-1,0x20|mask,0x20|mask,0x0C,0x0C,0x40]
    else:
        table, display = [0]*7, [0x38,0x38,0,0,0,0x0C,0x0C,0x40]
    if muted:
        display[5] |= 1
        if index in (1, 3, 5):
            display[3] |= 0x10
            display[4] |= 0x10
    return (_frame(0x43,table),_frame(0x31,display))


@_recipe_hook
def accepted_alert_phase(events, index, *, stimulus_sequence=None):
    """Join a complete literal table/display bundle to its native source step."""
    expected = phase_expected(index)
    previous = {"notification_requested":(0,0),"notification_accepted":(0,0)}
    for row in events:
        if row.get("state") not in previous:
            continue
        sequence, stamp = row.get("globalTxSequence"), row.get("hostMonotonicNs")
        old_sequence, old_stamp = previous[row["state"]]
        if type(sequence) is not int or sequence <= old_sequence or type(stamp) is not int or stamp <= 0 or stamp < old_stamp:
            raise Incomplete("alert notification identities/clocks were reused, missing or reordered")
        previous[row["state"]] = sequence,stamp
    for source_index, source in enumerate(events):
        if (source.get("state") != "stimulus_requested" or source.get("expected",{}).get("phase") != f"external_{index}"
                or (stimulus_sequence is not None and source.get("stimulusSequence") != stimulus_sequence)):
            continue
        declared = source.get("expected",{})
        muted = declared.get("muted")
        if SILENT_RIDE.get() and index in (1, 3, 5) and muted is False:
            continue
        alerts = declared.get("alerts")
        wanted_alerts = []
        if index in (1,3,5):
            band, frequency, bars, mask, _ = ALERT_CASES.get()[(index-1)//2]
            wanted_alerts = [{"band":band,"bandMask":mask,"frequencyMHz":frequency,"bars":bars,
                              "direction":"FRONT","priority":True,"junk":False}]
        actual_alerts = [{key:row.get(key) for key in wanted_alerts[0]} for row in alerts] if wanted_alerts and isinstance(alerts,list) else alerts
        if (not _exact(actual_alerts,wanted_alerts)
                or any(row.get("photoType") is not None and (type(row["photoType"]) is not int or row["photoType"] != 0) for row in alerts)
                or type(muted) is not bool or muted and not SILENT_RIDE.get()
                or declared.get("displayOn") is not True or declared.get("modeChar") != "L"
                or declared.get("mainVolume") != 4 or declared.get("muteVolume") != 0
                or any(declared.get(key) is not False for key in ("arrowBlink","bandBlink","bogeyCounterBlink"))):
            raise Incomplete("authored band was filtered or app policy changed the selected source configuration")
        when, sequence, source_id = source.get("requestedHostMonotonicNs"),source.get("stimulusSequence"),source.get("sourceIndex")
        if (type(when) is not int or when <= 0 or type(sequence) is not int or sequence <= 0
                or type(source_id) is not int or not index*360 <= source_id < (index+1)*360
                or type(source.get("replayOffsetSeconds")) not in (int,float)
                or abs(source["replayOffsetSeconds"]-source_id/3) > 1e-6):
            raise Incomplete("alert source phase/index/clock differs from the selected preset")
        notifications = source.get("notifications")
        packets = phase_packets(index, muted=muted)
        if not isinstance(notifications,list) or len(notifications) != 2:
            raise Incomplete("single-alert phase lacks its complete table/display plan")
        bundle, last_global, last_requested, last_accepted = [],0,when,when
        for ordinal, (notice, packet) in enumerate(zip(notifications,packets)):
            if (notice.get("ordinal") != ordinal or notice.get("channel") != "display_short"
                    or notice.get("kind") != ("alert_row" if ordinal == 0 else "display_frame")
                    or notice.get("bytesHex") != packet.hex().upper()
                    or (ordinal == 0 and (notice.get("alertRowIndex") != (1 if wanted_alerts else 0)
                        or notice.get("alertRowCount") != len(wanted_alerts)))):
                raise Incomplete("alert source packet plan is not the canonical selected phase")
            tagged = [row for row in events if row.get("state") == "notification_accepted"
                      and row.get("stimulusSequence") == sequence and row.get("emissionOrdinal") == ordinal]
            if not tagged:
                break
            if len(tagged) != 1:
                raise Incomplete("alert source emission was accepted more than once")
            accepted = tagged[0]
            requested = [row for row in events if row.get("state") == "notification_requested"
                         and row.get("globalTxSequence") == accepted.get("globalTxSequence")]
            if len(requested) != 1:
                raise Incomplete("accepted alert packet lacks its actual queue request")
            queued = requested[0]
            if (events.index(queued) <= source_index or events.index(accepted) <= events.index(queued)
                    or accepted.get("globalTxSequence",0) <= last_global
                    or accepted.get("hostMonotonicNs",0) < queued.get("hostMonotonicNs",0)
                    or queued.get("hostMonotonicNs",0) < last_requested
                    or accepted.get("hostMonotonicNs",0) < last_accepted):
                raise Incomplete("alert queue/table/display ordering is inconsistent")
            for row in (queued,accepted):
                if (row.get("stimulusSequence") != sequence or row.get("emissionOrdinal") != ordinal
                        or row.get("characteristic") != "B2CE" or row.get("payloadHex") != packet.hex().upper()
                        or row.get("payloadSha256") != hashlib.sha256(packet).hexdigest()):
                    raise Incomplete("alert acceptance bytes/hash/identity differ from its queued packet")
            bundle.append(accepted)
            last_global = accepted["globalTxSequence"]
            last_requested,last_accepted = queued["hostMonotonicNs"],accepted["hostMonotonicNs"]
        else:
            return {"phase_index":index,"request":source,"accepted_bundle":bundle,
                    "accepted_ns":last_accepted,"expected":expected,
                    "notification_acceptance_is_dut_ack":False}
    return None


def _non_target_version_rejection(row):
    """Canonical empty version request to a non-detector address class only.

    These destination IDs are defined by the official ESP SDK. This records a
    rejected request, with no accessory response or startup-enumeration claim.
    Broadcast 08 and both detector IDs 09/0A are deliberately outside scope.
    """
    try:
        raw=bytes.fromhex(row.get("commandHex",""))
    except (TypeError,ValueError):
        return None
    if (len(raw)!=7 or raw[0]!=0xAA or raw[-1]!=0xAB
            or raw[1]-0xD0 not in NON_TARGET_VERSION_DESTINATIONS or raw[2:5]!=bytes((0xE6,1,1))
            or raw[-2]!=sum(raw[:-2])%256 or row.get("commandHex")!=raw.hex().upper()
            or type(row.get("commandID")) is not int or row["commandID"]!=1
            or row.get("payloadHex")!="" or row.get("accepted") is not False
            or row.get("rejectionReason")!="invalidRequestHeader"):
        return None
    return raw[1]-0xD0


def audit_model(events, seed, anchor_index, *, closed=False, stopped_model_return=False):
    """No implicit app policy may be silently absorbed as the original model."""
    if stopped_model_return and not closed:
        raise Incomplete("Transient mute recovery requires a closed replay session")
    if type(anchor_index) is not int or not 0 <= anchor_index < len(events):
        raise Incomplete("alert model has no pre-Connect callback anchor")
    stop = [i for i,row in enumerate(events) if row.get("state") == "stopping"]
    end = len(events)
    if closed:
        if (len(stop) != 1 or events[stop[0]].get("sessionTransportActive") is not True
                or not events or events[-1].get("state") != "stopped"
                or sum(row.get("state") == "stopped" for row in events) != 1):
            raise Incomplete("alert final history lacks its unique active pre-stop boundary")
        end = stop[0]
        relevant = {"detector_command","notification_requested","notification_accepted","notification_dropped",
                    "notification_skipped","notification_delayed","stimulus_requested"}
        if any(row.get("state") in relevant for row in events[end+1:]):
            raise Incomplete("source callbacks occurred after the admitted final stop boundary")
    anchor = events[anchor_index]
    generation = anchor.get("transportGeneration")
    if type(generation) is not int or generation < 0:
        raise Incomplete("alert model generation is missing")
    sequence,stamp = None,None
    prior_displays = [_packet(row) for row in events[:anchor_index]
                      if row.get("state") == "notification_accepted"]
    prior_displays = [row for row in prior_displays if row is not None and row[3] == 0x31]
    display_on = bool(prior_displays and len(prior_displays[-1]) == 15
                      and prior_displays[-1][10]&0x04 and not prior_displays[-1][10]&1)
    display_commands, non_target_rejections = [],[]
    transient_mutes = []
    for row in events[anchor_index:end]:
        state = row.get("state")
        if state == "session_transport" and row.get("active") is not True:
            raise Incomplete("alert upstream session retired during observation")
        if state in {"notification_dropped","notification_skipped"}:
            raise Incomplete("alert source dropped or skipped a packet")
        if state == "notification_accepted":
            packet = _packet(row)
            if packet is not None and packet[3] == 0x31:
                if len(packet) != 15 or packet[10]&0x04 == 0:
                    raise Incomplete("display policy differs from the original on state")
                mute_bits = (bool(packet[10]&1), bool(packet[8]&0x10), bool(packet[9]&0x10))
                idle = packet[5:10] == bytes([0x38,0x38,0,0,0])
                if any(mute_bits) and not (transient_mutes and (all(mute_bits) or idle and mute_bits == (True,False,False))):
                    raise Incomplete("display policy or mute state differs from the original on/unmuted state")
                display_on = True
        if state != "detector_command":
            continue
        now,seq = row.get("hostMonotonicNs"),row.get("commandSequence")
        packet = _packet(row,command=True)
        non_target_id = _non_target_version_rejection(row)
        non_target = non_target_id is not None
        if (type(now) is not int or type(seq) is not int or seq <= 0
                or (sequence is not None and (seq != sequence+1 or now < stamp))
                or type(row.get("transportGeneration")) is not int or row["transportGeneration"] != generation
                or not _exact(row.get("modelState"),seed)
                or (not non_target and (row.get("accepted") is not True
                    or packet is None or type(row.get("commandID")) is not int or packet[3] != row["commandID"]
                    or row.get("payloadHex") != packet[5:-2].hex().upper()))
                or row.get("completingCharacteristic") != "B6D4"):
            raise Incomplete("app policy changed or retired the full original controlled model")
        if non_target:
            non_target_rejections.append(row)
        pid = row.get("commandID")
        if pid == 0x13 or pid in MUTATIONS:
            if (stopped_model_return or SILENT_RIDE.get()) and pid == 0x34 and _command_valid(row,0x34,b""):
                transient_mutes.append(row)
            elif (stopped_model_return or SILENT_RIDE.get()) and transient_mutes and pid == 0x35 and _command_valid(row,0x35,b""):
                transient_mutes.clear()
            elif pid == 0x33 and display_on and _command_valid(row,0x33,b""):
                display_commands.append(row)
            else:
                raise Incomplete("unselected app/detector mutation occurred during the passive alert matrix")
        sequence,stamp = seq,now
    if sequence is None:
        raise Incomplete("alert history contains no original modeled callback")
    result = {"generation":generation,"last_command_sequence":sequence,
            "display_on_noop_commands":display_commands,"all_model_fields_original":True,
            "non_target_rejections":non_target_rejections,
            "non_target_device_ids":[_non_target_version_rejection(row) for row in non_target_rejections],
            "non_target_scope":"canonical empty rejected version probes to defined non-detector IDs00..07; no successful reply claim; startup enumeration is not asserted",
            "scope":"original full callback model; canonical already-on display policy recorded separately"}
    if stopped_model_return:
        result["stopped_session_mutes"] = transient_mutes
    return result


@_recipe_hook
def _scenario(path, events):
    raw = Path(path).read_bytes()
    if len(raw) > 8_000_000:
        raise Incomplete("alert resolved scenario exceeds its bound")
    document = json.loads(raw)
    samples = document.get("samples")
    digest = hashlib.sha256(raw).hexdigest()
    resolved = [row for row in events if row.get("state") == "scenario_resolved"]
    configured = [row for row in events if row.get("state") == "configured"]
    if (document.get("schemaVersion") != 2 or document.get("origin") != "external"
            or not isinstance(samples,list) or len(samples) != 2520
            or len(resolved) != len(configured) or len(resolved) != 1
            or resolved[0].get("sha256") != digest or configured[0].get("scenarioSha256") != digest
            or resolved[0].get("sampleCount") != len(samples) or configured[0].get("totalSamples") != len(samples)
            or resolved[0].get("byteCount") != len(raw)
            or resolved[0].get("origin") != configured[0].get("scenarioOrigin") or configured[0].get("blinkProfile") != "steady"):
        raise Incomplete("alert scenario identity/preset is not immutable and complete")
    for index,row in enumerate(samples):
        phase = index//360
        alerts = []
        if phase in (1,3,5):
            band,frequency,bars,mask,_ = ALERT_CASES.get()[(phase-1)//2]
            alerts = [{"band":band,"bandMask":mask,"frequencyMHz":frequency,"strength":bars,
                       "direction":"FRONT","directionMask":0x20,"priority":True,"junk":False}]
        if (row.get("sourceIndex") != index or type(row.get("sourceIndex")) is not int
                or type(row.get("offsetSeconds")) not in (int,float) or abs(row["offsetSeconds"]-index/3)>1e-6
                or row.get("phase") != f"external_{phase}" or row.get("muted") is not False
                or row.get("scenarioArrowBlink") is not False
                or not _exact(row.get("alerts"),alerts)
                or row.get("detectorVolume") is not None or row.get("detectorMode") is not None):
            raise Incomplete("alert resolved samples differ from the complete selected seven-phase preset")
    return digest


def _latest_model(events):
    models = [row.get("modelState") for row in events if row.get("state") == "detector_command"]
    return models[-1] if models else None


def _wait_source(runner, index, *, deadline_ns, advance=False):
    control = runner.replay.next_change() if advance else None
    source_deadline = min(deadline_ns,time.monotonic_ns()+15*NS)
    while time.monotonic_ns() < source_deadline:
        _pump(runner)
        phase = accepted_alert_phase(runner.replay.events,index)
        if phase:
            return {**phase,"control":control}
        time.sleep(.05)
    raise Incomplete("selected alert phase has no complete locally accepted table/display bundle")


def _wait_native(runner, driver, phase, *, deadline_ns, label, after_ns=None):
    start = max(phase["accepted_ns"],after_ns or 0)
    if getattr(runner.args, "evidence_only", False) and phase["phase_index"] != 0:
        # After the connected baseline, each controlled phase is passive.
        # Retain both UI reads around the camera window even on a mismatch.
        _pump(runner)
        witness = driver.observe(label, deadline_ns=deadline_ns)
        if witness["host_bounds_ns"][0] < start:
            raise Incomplete("UI observation predates the selected source window")
        return {"result": "CAPTURED", "witness": witness}
    result = _wait_app(runner,driver,phase_expected(phase["phase_index"]),start_ns=start,label=label,
        deadline_ns=deadline_ns,judge=lambda **window:grade_android_phase(driver.observations,phase["phase_index"],
            start_ns=start,**window))
    _require_pass(result)
    return result


def _wire_baseline(runner, driver, seed, connection, *, label, capture_only):
    deadline_ns = connection["deadline_ns"]
    expected = CONNECTED if capture_only else phase_expected(0)
    while time.monotonic_ns() < deadline_ns:
        _pump(runner)
        witness = driver.observe(label,deadline_ns=deadline_ns)
        start, end = witness["host_bounds_ns"]
        if capture_only and (start < connection["action"]["host_bounds_ns"][1] or end > deadline_ns):
            raise Incomplete("original wire observation falls outside its Connect window")
        if (not all(_exact(witness["fields"].get(key),value) for key,value in expected.items())
                or witness["fields"].get("profile_label") != "Unknown"):
            continue
        try:
            source = find_user_bytes_baseline(runner.replay.events,seed,
                before_ns=start,after_event_index=connection["after_event_index"])
        except Incomplete:
            continue
        return {**source,"witness":witness}
    context = "connected" if capture_only else "primary-idle"
    raise Incomplete(f"fresh original six-byte reply and {context}/Unknown app context were not observed")


def _hold(runner, proof, phase, name, *, witness=None):
    runner.wait(1.2)
    _pump(runner)
    latest = [row for row in runner.replay.events if row.get("state") == "stimulus_requested"]
    end = time.monotonic_ns()
    if (not latest or latest[-1].get("expected",{}).get("phase") != f"external_{phase['phase_index']}"
            or end-NS < phase["accepted_ns"] or (witness and end-NS < witness["host_bounds_ns"][1])):
        raise Incomplete("physical observation did not remain wholly inside its accepted source/UI phase")
    proof["stages"].append({"name":name,"phase_index":phase["phase_index"],
        "window_ns":[end-NS,end],"accepted_ns":phase["accepted_ns"],
        "app_source_id":witness["source_id"] if witness else None})
    runner.camera.mark("jbv1_alert_"+name,phase_index=phase["phase_index"])


def installed_mute_expected(mode, fixed_stationary, settings):
    if mode != "installed" or not fixed_stationary:
        return mode == "installed"
    enabled = settings["switches"].get("Mute while stationary")
    if type(enabled) is not bool:
        raise Incomplete("Fixed-location alert test requires the installed Mute while stationary switch")
    return enabled


def run_alert_matrix(runner):
    mode = getattr(runner.args, "jbv1_alert_policy", None)
    token = SILENT_RIDE.set(mode == "installed")
    cases_token = ALERT_CASES.set(POLICY_CASES if mode else CASES)
    try:
        return _run_alert_matrix(runner, mode)
    finally:
        ALERT_CASES.reset(cases_token)
        SILENT_RIDE.reset(token)


def _connect_original(directory, ref, name):
    path = directory / name
    if ref["path"] != name or path.is_symlink():
        raise Incomplete("initial Connect original changed location")
    data = path.read_bytes()
    if ref["size_bytes"] != len(data) or hashlib.sha256(data).hexdigest() != ref["sha256"]:
        raise Incomplete("initial Connect original changed")
    return data.decode()


def _connect_reply(directory, action, index, code):
    response = _connect_original(directory, action["raw_control_response"], f"action-{index:05d}-response.txt")
    if re.findall(r"^INSTRUMENTATION_CODE:.*$", response, re.MULTILINE) != [f"INSTRUMENTATION_CODE: {code}"]:
        raise Incomplete("incorrect completion code in the original Connect controller reply")
    try:
        return AndroidDevice._popup_fields(response)
    except AndroidError as exc:
        raise Incomplete("invalid initial Connect controller reply") from exc


def _verify_connect_refusal(directory, action, rows):
    """Read the first controller reply before permitting a fresh initial Connect."""
    sources = [row for row in rows if row["source_id"] == action.get("source_id")]
    if len(sources) != 1:
        raise Incomplete("initial Connect refusal has no unique observation")
    source = sources[0]
    baseline = rows[0]
    receipt = action["control_receipt"]
    if (action.get("kind") != "connect" or action.get("outcome") != "error"
            or action.get("error_code") != "controller_rejected_or_uncertain" or action.get("input_method") != "semantic_click"
            or any(action.get(key) != source.get(key) or source.get(key) != baseline.get(key) for key in ("boot_id", "session_id"))
            or source["foreground_activity"] != PACKAGE + "/.MainActivity" or source["package"] != PACKAGE
            or source["fields"].get("connected") is not False or source["fields"].get("screen") != "main"
            or source["observer_apk_sha256"] != baseline["observer_apk_sha256"]
            or source["observer_apk_sha256"] != receipt.get("observer_apk_sha256")
            or source["observer_version"] != OBSERVER_VERSION or not _bounds(action["host_bounds_ns"])
            or not _bounds(source["host_bounds_ns"]) or source["host_bounds_ns"][1] > action["host_bounds_ns"][0]):
        raise Incomplete("initial Connect refusal is not bound to the disconnected phone and observer")

    raw = action["raw_source"]
    xml = _connect_original(directory, raw, "action-00001-source.xml")
    if (raw["sha256"] != source["ui_xml_sha256"] or any(raw[key] != source[key] for key in
            ("boot_id", "foreground_activity", "host_bounds_ns"))):
        raise Incomplete("initial Connect refusal has no matching source capture")
    buttons = [node for node in parse_ui(xml) if CONNECT.matches(node)]
    if len(buttons) != 1:
        raise Incomplete("initial Connect original has no unique clickable Connect")
    button = buttons[0]
    desc = AndroidDevice._control_description(button)
    payload = json.loads(base64.b64decode(receipt["request_target_base64"], validate=True))
    selector = {k: v for k, v in vars(CONNECT).items() if v is not None}
    if (not button.enabled or payload.get("path") != [desc] or not _exact(payload.get("selector"), selector)
            or not _exact(payload.get("target_steps"), 0) or payload.get("clickable_ancestor") is not False
            or payload.get("checkable_target") is not False or payload.get("context") != []
            or action.get("target") != {"resource_id":button.resource_id,"text":button.text,
                                        "content_desc":button.content_desc,"bounds":list(button.bounds)}):
        raise Incomplete("initial Connect refusal used a different target")

    fields = _connect_reply(directory, action, 1, 0)
    if any(receipt.get(key) != value for key, value in fields.items()):
        raise Incomplete("initial Connect refusal reply differs from its receipt")
    required = {"control_error":"foreground_package_changed", "action_attempted":"false", "accepted":"unknown",
                "action_id":"16", "control_action":"click", "control_protocol":"4", "control_version":OBSERVER_VERSION,
                "before_ns":"0", "action_start_ns":"0", "action_end_ns":"0", "target_role":"anchor",
                "target_base64":"", "target_actions":""}
    if (not all(fields.get(k) == v for k, v in required.items()) or receipt.get("response_admitted") is not True
            or not re.fullmatch(r"[0-9a-f]{32}",fields.get("request",""))
            or not 0 < int(fields["device_start_ns"]) <= int(fields["device_end_ns"])):
        raise Incomplete("initial Connect does not prove the controller sent zero input")


def _first_connect(driver, deadline):
    try:
        return driver.semantic_click("connect", CONNECT)
    except AndroidForegroundChangedBeforeControl as exc:
        # No controller was invoked. Confirm the launcher independently
        # before reopening Main, never reuse the old button selection.
        previous = exc.snapshot
        observer = previous.observer_apk_sha256
        atomic_json(driver.directory/"initial-connect-foreground.json", {
            "input_attempted": False, "host_end_ns": exc.host_end_ns, "boot_id": previous.boot_id,
            "expected_foreground": previous.foreground_activity, "observed_foreground": exc.foreground})
        if (driver.actions or not driver.observations or exc.foreground != "com.zui.launcher/.drawer.DrawerLauncher"
                or not _disconnected_main(previous) or previous.boot_id != driver.boot_id
                or not observer or observer != driver.observations[0].get("observer_apk_sha256")
                or time.monotonic_ns() >= deadline):
            raise
        launcher = driver.device.snapshot(deadline_ns=deadline)
        if (launcher.host_start_ns < exc.host_end_ns or launcher.foreground_activity != exc.foreground
                or launcher.boot_id != driver.boot_id or launcher.observer_apk_sha256 != observer
                or time.monotonic_ns() >= deadline or not driver.reopen_initial_main(launcher)):
            raise
        after = time.monotonic_ns()
    except AndroidControlError as exc:
        if (len(driver.actions) != 1 or exc.code != "controller_rejected_or_uncertain"
                or exc.control_receipt.get("control_error") != "foreground_package_changed"):
            raise
        first = driver.actions[0]
        _verify_connect_refusal(driver.directory, first, driver.observations)
        if time.monotonic_ns() >= deadline:
            raise Incomplete("initial Connect expired after a refused input")
        after = first["host_bounds_ns"][1]
        observer = first["control_receipt"]["observer_apk_sha256"]
    last = "no fresh foreground observation"

    def ready(snapshot):
        nonlocal after, last
        if snapshot.boot_id != driver.boot_id:
            raise Incomplete("Android rebooted after the first Connect admission")
        if snapshot.observer_apk_sha256 != observer:
            raise Incomplete("Android observer changed after the first Connect admission")
        if snapshot.host_start_ns < after or time.monotonic_ns() >= deadline:
            raise Incomplete("Initial Connect lacks a fresh observation inside its original deadline")
        if _disconnected_main(snapshot):
            return True
        if snapshot.foreground_activity == PACKAGE + "/.V1Screen":
            raise Incomplete("JBV1 already entered V1Screen after refused Connect")
        last = snapshot.foreground_activity
        if not last.startswith(PACKAGE + "/") and last != "com.zui.launcher/.drawer.DrawerLauncher":
            last = "another app"
        if driver.reopen_initial_main(snapshot):
            after = time.monotonic_ns()
        return False

    try:
        return driver.semantic_click("connect", CONNECT, snapshot_ready=ready, deadline_ns=deadline)
    except AndroidObservationDeadline as exc:
        raise Incomplete(f"Initial Connect refused before dispatch. Last foreground while waiting for "
                         f"disconnected Main was {last} ({exc.code})") from exc


def _run_alert_matrix(runner, mode):
    """Use the admitted camera/DUT/app owners; all actual controls are Connect."""
    from behavior_capture import ReplaySession
    if runner.camera is None or runner.capture_finished or runner.journal is None:
        raise Incomplete("broader alerts need the existing camera and DUT recovery owner")
    baseline = runner.journal.value["baseline"]
    if (baseline["device"].get("proxy_ble") is not True or baseline["obd"].get("enabled") is not False
            or baseline["slots"].get("enabled") is not False):
        raise Incomplete("broader alerts require saved proxy enabled, OBD/AutoPush disabled")
    from jbv1_fixture import copy_model
    fixture = copy_model(runner,recipe_value("FIXTURE_SUITE", FIXTURE_SUITE),loader=load_alert_model)
    seed = fixture["model"]
    backend,digest = runner.args.android_observation,runner.args.android_observer_apk_sha256
    device = AndroidDevice.select(runner.args.android_serial,adb=runner.args.adb or "adb",
        observation_backend=backend,observer_apk_sha256=digest)
    info,app = device.info(),device.package_info(PACKAGE)
    if backend != "observer" or (app.version_name,app.version_code) != SELECTED_APP_BUILD.get():
        raise Incomplete("broader alert native scope is the selected observer/tablet app tuple")
    _prepare_awake(runner,device,info,backend=backend,observer_sha256=digest)
    directory = Path(runner.directory)/"jbv1"
    directory.mkdir(mode=0o700,exist_ok=False)
    atomic_json(Path(runner.directory)/RECOVERY_FILE,{"schema":1,"identity":_identity(runner.expected),
        "package":PACKAGE,"serial":info.serial,"adb":device.adb,"version_name":app.version_name,
        "version_code":app.version_code,"boot_id":info.boot_id,"observation_backend":backend,
        "observer_apk_sha256":digest,"baseline":{"connected":False,"foreground_activity":PACKAGE+"/.MainActivity"},
        "baseline_kind":"explicit_disconnected_Main_return","settings_intents":[],"app_mute_intents":[],
        "app_mute_restoration":"not_needed","restoration":"required","stage":"launch_intent"})
    close_returned_main(runner, device, info)
    device.launch(PACKAGE)
    initial = wait_for_main(device, info.boot_id, runner.directory)
    if mode:
        from jbv1_silent_ride import prepare, verify_fixture
        initial = prepare(runner, device, mode)
        if FIXED_STATIONARY.get():
            SILENT_RIDE.set(installed_mute_expected(mode, True, verify_fixture(runner.directory, mode)))
    proof = {"schema":1,"identity":_identity(runner.expected),"scope":recipe_value("SCOPE", SCOPE),"clear_semantics":CLEAR_SCOPE,
        "checks":[],"stages":[],"phases":[],"connections":[],"collection_completed":False,"fixture":fixture,
        "app_version":app.version_name,"app_db_metadata_fully_restored":False, "alert_policy":mode,
        "k_frequency_mhz":ALERT_CASES.get()[1][1]}
    if FIXED_STATIONARY.get():
        proof["fixed_location"] = dict(GPS_FIXTURE)
    path = directory/recipe_value("PROOF_FILE", PROOF_FILE)
    model_owner = Path(runner.directory)/recipe_value("RECOVERY_MARKER", RECOVERY_MARKER)
    model_return = {"schema":1,"identity":_identity(runner.expected),"original_model":deepcopy(seed),
        "source_started":False,"restoration":"required"}
    atomic_json(model_owner,model_return)
    driver = Jbv1Driver(device,directory/"android",session_id="alerts-"+str(time.monotonic_ns()),
        package=PACKAGE,read_fields=read_alert_fields)
    driver._record(initial,"original_disconnected_main")
    runner.plan["jbv1"] = {"proof_file":"jbv1/"+recipe_value("PROOF_FILE", PROOF_FILE),"scope":recipe_value("SCOPE", SCOPE)}
    atomic_json(Path(runner.directory)/"observations.json",runner.plan)
    replay,normal,failure = None,None,None
    def save():
        proof.update(android_observations=driver.observations,android_actions=driver.actions,
                     android_observation_errors=driver.observation_errors)
        atomic_json(path,proof)
    try:
        runner.browser_open()
        runner.save_display({"bleConnected":0x07E0,"bleDisconnected":0xF800,
                             "hideBleIcon":False,"brightness":200},"jbv1-alert-topology")
        slots = runner.http.request("/api/autopush/slots")
        slot = slots["activeSlot"]
        if slots["slots"][slot]["alertPersist"] != 0:
            runner.journal.validate_persistence_change(slots,slot)
            runner.journal.persistence_intent(slot,0)
            runner.set_persistence(slot,slots,0)
        normal = runner.mode("normal")
        if normal["persist"] != 0 or normal["enabled"] is not False:
            raise Incomplete("broader alerts did not enter normal/zero-persistence/AutoPush-disabled")
        proof["normal_before"] = normal
        if getattr(runner.args, "shared_session", None) is not None:
            runner.admit_idle_camera(normal)
        executable = Path(runner.args.replay_executable) if getattr(runner.args,"replay_executable",None) else Path(__import__('behavior_capture').__file__).resolve().parents[2]/"tools/v1replay/.build/v1replay"
        replay = ReplaySession(executable,directory/"replay","jbv1",authored=alert_scenario(),detector_volume=4)
        atomic_json(replay.out_dir/"detector-state.json",seed)
        runner.replay = replay
        model_return["source_started"] = True
        atomic_json(model_owner,model_return)
        replay.start()
        proof["initial_idle"] = replay.release_after_idle(3,pump=runner.pump)
        phase = _wait_source(runner,0,deadline_ns=time.monotonic_ns()+15*NS)
        hidden = [row for row in replay.events if row.get("state") == "advertising_state"]
        hidden = hidden[-1] if hidden else {}
        if (not all(hidden.get(key) is True for key in ("hiddenAfterSubscribe","hideAfterSubscribeConfigured","displaySubscribed"))
                or hidden.get("advertising") is not False):
            raise Incomplete("upstream advertisement is not hidden before Connect")
        commands = [(i,row) for i,row in enumerate(replay.events) if row.get("state") == "detector_command"]
        if not commands or not _exact(_latest_model(replay.events),seed):
            raise Incomplete("actual pre-Connect fixture differs from independent original L/7F/4 seed")
        proof.update(hidden_upstream=hidden,upstream_anchor_index=commands[-1][0],
                     upstream_anchor=commands[-1][1],detector_before_phone=deepcopy(seed))
        audit_model(replay.events,seed,proof["upstream_anchor_index"])
        _hold(runner,proof,phase,"before_phone")
        connect_start = len(replay.events)
        deadline = time.monotonic_ns()+60*NS
        action = _first_connect(driver, deadline)
        proof["connections"].append({"action":action,"deadline_ns":deadline,"after_event_index":connect_start})
        capture_only = (getattr(runner.args, "evidence_only", False)
                        and recipe_value("FIXTURE_SUITE", FIXTURE_SUITE) == "jbv1-multiple-alerts")
        if capture_only:
            # Both connections must establish the selected model. An unexpected
            # warning on either connected screen is itself an observation.
            _wait_app(runner, driver, CONNECTED, start_ns=max(phase["accepted_ns"], action["host_bounds_ns"][1]),
                      deadline_ns=deadline, label="initial_connected")
        else:
            _wait_native(runner,driver,phase,deadline_ns=deadline,label="initial_connected_clear")
        original = _wire_baseline(runner, driver, seed, proof["connections"][-1],
                                  capture_only=capture_only, label="initial_original_wire")
        proof["original_wire"] = original
        _hold(runner,proof,phase,"connected_clear",witness=original["witness"])
        for name,index in recipe_value("STAGES", STAGES)[2:]:
            pending = time.monotonic_ns()
            deadline = pending+45*NS
            phase = _wait_source(runner,index,deadline_ns=deadline,advance=True)
            result = _wait_native(runner,driver,phase,deadline_ns=deadline,label=name)
            audit_model(replay.events,seed,proof["upstream_anchor_index"])
            _hold(runner,proof,phase,name,witness=result["witness"])
            settled = _wait_native(runner,driver,phase,deadline_ns=deadline,label=name+"_after_physical_window",
                                   after_ns=proof["stages"][-1]["window_ns"][1])
            proof["phases"].append({"phase":phase,"native":result,"settled_native":settled,"pending_ns":pending,
                                    "deadline_ns":deadline,"closed_ns":time.monotonic_ns()})
            save()
        # One fresh phone connection issues the independent original11/12 again.
        # This is a readback/reconnect, with no mode/volume/programming input.
        deadline = time.monotonic_ns()+60*NS
        device.force_stop(PACKAGE)
        device.launch(PACKAGE)
        off = driver.observe("final_disconnected_main",deadline_ns=deadline)
        if off["fields"].get("connected") is not False:
            raise Incomplete("final read did not start at explicit disconnected Main")
        connect_start = len(replay.events)
        action = driver.semantic_click("final_read_connect",_selector("btConnect",text="Connect",clickable=True))
        proof["connections"].append({"action":action,"deadline_ns":deadline,"after_event_index":connect_start})
        final_wire = _wire_baseline(runner, driver, seed, proof["connections"][-1],
                                    capture_only=capture_only, label="final_original_wire")
        proof["final_wire"] = final_wire
        audit_model(replay.events,seed,proof["upstream_anchor_index"])
        after = runner.status()
        if any(after.get(key) != normal.get(key) for key in ("git","image","boot","mode","slot","persist","enabled")):
            raise Incomplete("DUT identity/configuration changed during broader alerts")
        proof["normal_after"] = after
        proof["collection_completed"] = True
    except BaseException as exc:  # noqa: BLE001 - preserve original failure through independent cleanup
        failure = exc
        proof.update(error=type(exc).__name__,reason=str(exc),collection_completed=False)
    finally:
        save()
        if replay is not None:
            try:
                final = replay.finish(proof["collection_completed"])
                if final.get("graceful_stop_confirmed") is True:
                    runner.replay = None
                proof["replay_sha256"] = hashlib.sha256((directory/"replay/behavior_replay_result.json").read_bytes()).hexdigest()
                model_anchor = proof.get("upstream_anchor_index")
                if model_anchor is None:
                    if proof["connections"] or driver.actions:
                        raise Incomplete("app controls occurred without an admitted pre-Connect model anchor")
                    candidates = [i for i,row in enumerate(final["events"]) if row.get("state") == "detector_command"]
                    if not candidates:
                        raise Incomplete("pre-stage failure has no independent original modeled callback")
                    model_anchor = candidates[0]
                    proof["cleanup_model_anchor"] = {"index":model_anchor,"event":final["events"][model_anchor],
                        "scope":"first actual callback for equipment-return audit after pre-stage failure; no collection admission"}
                proof["source_audit"] = audit_model(final["events"],seed,model_anchor,closed=True)
                proof["scenario_sha256"] = _scenario(directory/"replay/replay_scenario.json",final["events"])
                if not _exact(json.loads((directory/"replay/detector-state.json").read_text()),seed):
                    raise Incomplete("final flushed controlled detector model is not the original")
                if final.get("graceful_stop_confirmed") is not True:
                    raise Incomplete("broader-alert source stop remains unverified")
                model_return.update(restoration="verified",replay_sha256=proof["replay_sha256"])
                atomic_json(model_owner,model_return)
                if hashlib.sha256(Path(fixture["source"]["path"]).read_bytes()).hexdigest() != fixture["source"]["sha256"]:
                    raise Incomplete("caller-supplied independent detector model changed during the run")
                proof["checks"] = [{"check":recipe_value("CHECKS", CHECKS)[4],"result":"PASS",
                    "scope":"original full callback model and final disk; app/DUT return delegated to shared recovery owner",
                    "fresh_postmatrix_wire":proof.get("final_wire"),"source_audit":proof["source_audit"]}]
                if final.get("lifecycle_completed") is not True:
                    raise Incomplete("broader-alert source did not complete its selected phases and graceful shutdown")
            except BaseException as exc:  # noqa: BLE001 - DUT/app owners still run
                failure = failure or exc
                proof.update(final_error=str(exc),collection_completed=False)
        if normal is not None and runner.replay is None:
            try:
                current = runner.status()
                if any(current.get(key) != normal.get(key) for key in ("git","image","boot","mode","slot","persist","enabled")):
                    raise Incomplete("DUT changed before replay-target admission")
                # The last optical window, final phone readback and graceful
                # source shutdown have all finished. Do not record a blank
                # maintenance reboot as part of the multiple-alert movie.
                if (proof["collection_completed"] and getattr(runner.args, "finalizer", None) is not None
                        and runner.args.suite == "jbv1-multiple-alerts"):
                    runner.camera.release(True, after_recording=runner.observe_replay_target)
                    runner.capture_finished = True
                else:
                    runner.observe_replay_target()
            except BaseException as exc:  # noqa: BLE001 - retain configuration recovery failure
                failure = failure or exc
                proof.update(target_admission_error=str(exc),collection_completed=False)
        elif normal is not None:
            proof.update(target_admission_error="source stop is unverified; existing Runner retains the replay owner",collection_completed=False)
        for check in (recipe_value("CHECKS", CHECKS)[4],):
            if not any(row.get("check") == check for row in proof["checks"]):
                proof["checks"].append({"check":check,"result":"INCOMPLETE","reason":str(failure) if failure else "required evidence absent"})
        save()
        runner.checks.extend(proof["checks"])
    if failure is not None:
        raise failure
    return []


def _source_admission(directory, proof):
    replay_path = directory/"jbv1/replay/behavior_replay_result.json"
    if hashlib.sha256(replay_path.read_bytes()).hexdigest() != proof.get("replay_sha256"):
        raise Incomplete("alert replay source changed after its final drain")
    replay = json.loads(replay_path.read_text())
    if (replay.get("lifecycle_completed") is not True or replay.get("graceful_stop_confirmed") is not True
            or replay.get("controlled_phases_completed") is not True or replay.get("completion_kind") != "controlled_phases"
            or replay.get("errors") != [] or type(replay.get("returncode")) is not int or replay["returncode"] != 0):
        raise Incomplete("alert source lifecycle did not complete the selected controlled phases")
    seed_name = proof.get("fixture",{}).get("source",{}).get("selected_model_path")
    if not isinstance(seed_name,str) or Path(seed_name).name != seed_name:
        raise Incomplete("original alert fixture is not its owned run-local canonical copy")
    seed_path = directory/seed_name
    if hashlib.sha256(seed_path.read_bytes()).hexdigest() != proof.get("fixture",{}).get("source",{}).get("selected_model_sha256"):
        raise Incomplete("immutable original alert fixture changed")
    seed = load_detector_model(seed_path)["model"]
    if not _exact(seed,proof.get("fixture",{}).get("model")) or not _exact(seed,proof.get("detector_before_phone")):
        raise Incomplete("alert fixture does not match the actual pre-Connect original")
    if not _exact(json.loads((directory/"jbv1/replay/detector-state.json").read_text()),seed):
        raise Incomplete("alert final disk differs from the original model")
    events = replay["events"]
    source_audit = audit_model(events,seed,proof.get("upstream_anchor_index"),closed=True)
    if not _exact(events[proof["upstream_anchor_index"]],proof.get("upstream_anchor")):
        raise Incomplete("alert pre-Connect source anchor changed")
    stop = next(i for i,row in enumerate(events) if row.get("state") == "stopping")
    prefix = events[:stop]
    if _scenario(directory/"jbv1/replay/replay_scenario.json",prefix) != proof.get("scenario_sha256"):
        raise Incomplete("alert resolved source changed after final admission")
    hidden = proof.get("hidden_upstream",{})
    if (hidden not in prefix or hidden.get("advertising") is not False
            or not all(hidden.get(key) is True for key in ("hiddenAfterSubscribe","hideAfterSubscribeConfigured","displaySubscribed"))):
        raise Incomplete("upstream isolation is not bound to the actual final source")
    controls = replay.get("control_requests")
    if not isinstance(controls,list) or len(controls) != 6:
        raise Incomplete("alert source has no exact six controlled transitions")
    phases = {index:accepted_alert_phase(prefix,index) for index in range(7)}
    if any(value is None for value in phases.values()):
        raise Incomplete("an alert phase lacks its canonical accepted bundle")
    if SILENT_RIDE.get():
        for index in (1, 3, 5):
            before_frame = prefix[:prefix.index(phases[index]["request"])]
            commands = [row for row in before_frame if row.get("state") == "detector_command"
                        and row.get("commandID") in (0x34, 0x35)]
            if not commands or not _command_valid(commands[-1], 0x34, b""):
                raise Incomplete("Silent Ride feedback has no preceding accepted mute command")
    for index,control in enumerate(controls,1):
        bounds = [control.get("request_before_ns"),control.get("request_after_ns")]
        after = control.get("after_event_index")
        if (control.get("control_sequence") != index or type(control.get("control_sequence")) is not int
                or control.get("control") != "next_change" or control.get("from_phase") != f"external_{index-1}"
                or control.get("expected_phase") != f"external_{index}" or not _bounds(bounds)
                or type(after) is not int or not 0 <= after < len(prefix)
                or prefix.index(phases[index]["request"]) < after
                or phases[index]["request"]["requestedHostMonotonicNs"] < bounds[0]
                or phases[index-1]["accepted_ns"] > bounds[0]):
            raise Incomplete("alert transition is not causally bound to its actual once-only phase control")
    return prefix,phases,source_audit


def _raw_observations(directory, proof):
    rows = proof.get("android_observations")
    if not isinstance(rows,list) or not rows:
        raise Incomplete("alert collection has no native app captures")
    first = rows[0]
    if _admit(rows,session_id=first.get("session_id"),boot_id=first.get("boot_id"),package=PACKAGE):
        raise Incomplete("alert native source sequence is not bound to one app boot/session")
    for row in rows:
        name = row.get("ui_xml_path")
        if not isinstance(name,str) or Path(name).name != name or not re.fullmatch(r"ui-[0-9]{5}\.xml",name):
            raise Incomplete("alert raw native XML path is not a retained source filename")
        path = directory/"jbv1/android"/name
        if path.is_symlink():
            raise Incomplete("alert native source may not redirect outside its run")
        raw = path.read_bytes()
        if hashlib.sha256(raw).hexdigest() != row.get("ui_xml_sha256"):
            raise Incomplete("alert native source bytes changed")
        decoded = raw.decode()
        derived = read_alert_fields(SimpleNamespace(nodes=parse_ui(decoded), raw_xml=decoded, foreground_activity=row["foreground_activity"]))
        if not _exact(derived,row.get("fields")):
            raise Incomplete("stored alert fields differ from independently re-read raw native XML")
        if (row.get("observation_backend") != "observer" or row.get("observer_apk_sha256") != first.get("observer_apk_sha256")
                or row.get("observer_version") != first.get("observer_version")):
            raise Incomplete("alert observer identity changed")
    return rows


def _verify_connect_inputs(directory, proof, rows):
    connections = proof.get("connections")
    actions = proof.get("android_actions")
    if isinstance(actions, list) and len(actions) == 3 and len(connections or []) == 2:
        _verify_connect_refusal(directory/"jbv1/android", actions[0], rows)
        fresh_rows = [row for row in rows if row["source_id"] == actions[1].get("source_id")]
        if len(fresh_rows) != 1:
            raise Incomplete("renewed Connect lacks its unique pre-input observation")
        fresh = fresh_rows[0]
        accepted = actions[1]["control_receipt"]
        native = _connect_reply(directory/"jbv1/android", actions[1], 2, -1)
        if (native.get("action_attempted") != "true" or native.get("accepted") != "true" or native.get("control_error")
                or native.get("target_base64") != accepted.get("request_target_base64")
                or any(native.get(k) != accepted.get(k) for k in ("request","control_version","control_protocol","control_action","action_id"))):
            raise Incomplete("renewed Connect lacks its original accepted controller reply")
        if (not re.fullmatch(r"[0-9a-f]{32}", actions[1]["control_receipt"].get("request",""))
                or fresh["boot_id"] != actions[0]["boot_id"] or fresh["session_id"] != actions[0]["session_id"]
                or fresh["host_bounds_ns"][0] < actions[0]["host_bounds_ns"][1]
                or actions[0]["control_receipt"]["request"] == actions[1]["control_receipt"].get("request")
                or actions[0]["host_bounds_ns"][0] < connections[0]["deadline_ns"] - 60*NS):
            raise Incomplete("renewed initial Connect lacks a fresh source in the same input window")
        actions = actions[1:]
    if (not isinstance(connections,list) or len(connections) != 2
            or [row.get("action",{}).get("kind") for row in connections] != ["connect","final_read_connect"]
            or not _exact([row["action"] for row in connections],actions)):
        raise Incomplete("broader alerts require exactly the two retained Connect inputs and no settings controls")
    connect_selector = {key:value for key,value in vars(CONNECT).items() if value is not None}
    for connection in connections:
        action = connection["action"]
        source = [row for row in rows if row["source_id"] == action.get("source_id")]
        if (len(source) != 1 or _native_input(source[0],action,rows,connect_selector) is None
                or source[0]["fields"].get("connected") is not False or source[0]["fields"].get("screen") != "main"
                or type(connection.get("deadline_ns")) is not int or action["host_bounds_ns"][1] > connection["deadline_ns"]):
            raise Incomplete("Connect control lacks its once-only accepted native Main/button/source binding")
    return connections


def _regrade_native(proof, rows, prefix, phases, *, directory):
    connections = _verify_connect_inputs(directory, proof, rows)
    saved = proof.get("phases")
    if not isinstance(saved,list) or [row.get("phase",{}).get("phase_index") for row in saved] != list(range(1,7)):
        raise Incomplete("all exact six app-phase results are required")
    results = []
    for item in saved:
        phase = item["phase"]
        index = phase["phase_index"]
        if (not _exact({key:phase.get(key) for key in phases[index]},phases[index])
                or item.get("native",{}).get("result") != "PASS" or type(item.get("pending_ns")) is not int
                or item.get("deadline_ns") != item["pending_ns"]+45*NS
                or item["pending_ns"] > phase["control"]["request_before_ns"]
                or not _bounds([phase["accepted_ns"],item["closed_ns"]]) or item["closed_ns"] > item["deadline_ns"]):
            raise Incomplete("an alert app phase changed its original control/deadline or live result")
        result = grade_android_phase(rows,index,start_ns=phase["accepted_ns"],deadline_ns=item["deadline_ns"],
                                     observed_until_ns=item["closed_ns"])
        if result["result"] != "PASS" or not _exact(result["witness"],item["native"].get("witness")):
            raise Incomplete("an alert live native result does not match final raw app evidence")
        stage = [row for row in proof["stages"] if row["phase_index"] == index]
        if len(stage) != 1 or item.get("settled_native",{}).get("result") != "PASS":
            raise Incomplete("alert phase lacks its post-camera-window native observation")
        settled = grade_android_phase(rows,index,start_ns=stage[0]["window_ns"][1],deadline_ns=item["deadline_ns"],
                                      observed_until_ns=item["closed_ns"])
        if settled["result"] != "PASS" or not _exact(settled["witness"],item["settled_native"].get("witness")):
            raise Incomplete("alert state was not independently seen after its physical settled interval")
        results.append(result)
    for key,connection in zip(("original_wire","final_wire"),connections):
        wire = proof.get(key,{})
        witness = wire.get("witness",{})
        if witness not in rows or witness.get("fields",{}).get("profile_label") != "Unknown":
            raise Incomplete("original/final independent wire read lacks its actual Unknown app context")
        expected = phase_expected(0)
        if any(not _exact(witness["fields"].get(name),value) for name,value in expected.items()):
            raise Incomplete("original/final independent wire read lacks its positive primary-idle state")
        derived = find_user_bytes_baseline(prefix,proof["fixture"]["model"],
            before_ns=witness["host_bounds_ns"][0],after_event_index=connection["after_event_index"])
        if not _exact({key:wire.get(key) for key in derived},derived):
            raise Incomplete("stored original/final six-byte source proof changed")
        if (witness["host_bounds_ns"][0] < connection["action"]["host_bounds_ns"][1]
                or witness["host_bounds_ns"][1] > connection["deadline_ns"]):
            raise Incomplete("original/final app readback falls outside its unchanged Connect deadline")
    if proof["final_wire"]["query"]["hostMonotonicNs"] <= saved[-1]["closed_ns"]:
        raise Incomplete("final original query did not follow the whole alert matrix")
    return {"check":recipe_value("CHECKS", CHECKS)[1],"result":"PASS","scope":recipe_value("SCOPE", SCOPE),"phases":results,
            "policy_filtering_qualified":SILENT_RIDE.get(),"clear_semantics":CLEAR_SCOPE}


def grade_physical_rows(rows, *, expected=None, clear=False, reference=None, laser=False, badge="green"):
    from behavior_visual import _absent, _visible
    physical = {"result":"PASS","scope":"physical Laser primary unqualified" if laser else "physical settled primary/clear"}
    if not rows:
        return {"result":"INCOMPLETE","reason":"no native exposures"},{"result":"INCOMPLETE"}
    if laser:
        physical.update(result="NOT_QUALIFIED",reason="native Laser frames retained; no independent physical LASER decoder")
    elif clear:
        states = [_absent(row,reference)[0] for row in rows]
        physical["result"] = "FAIL" if "present" in states else "PASS" if all(value == "absent" for value in states) else "INCOMPLETE"
    elif expected is not None:
        complete = [row for row in rows if _visible(row) and all(row.get(key) is not None for key in expected)]
        physical["result"] = ("FAIL" if any(any(not _exact(row[key],value) for key,value in expected.items()) for row in complete)
                              else "PASS" if len(complete) == len(rows) else "INCOMPLETE")
    badges = [row.get("ble_badge",{}) for row in rows]
    topology = {"result":"FAIL" if any(item.get("state") == "readable" and item.get("color") != badge for item in badges)
                else "PASS" if all(item.get("state") == "readable" and item.get("color") == badge for item in badges) else "INCOMPLETE",
                "expected_color":badge}
    return physical,topology


def analyze_alert_matrix(directory, *, frames_factory=None):
    proof = json.loads((Path(directory)/"jbv1"/recipe_value("PROOF_FILE", PROOF_FILE)).read_bytes())
    mode = proof.get("alert_policy")
    settings = None
    if mode:
        from jbv1_silent_ride import verify_fixture
        settings = verify_fixture(directory, mode)
    fixed = "fixed_location" in proof
    if fixed and proof["fixed_location"] != GPS_FIXTURE:
        raise Incomplete("Alert capture has an unknown fixed location")
    k_mhz = proof.get("k_frequency_mhz", CASES[1][1])
    allowed = (CASES[1][1], POLICY_CASES[1][1]) if mode else (CASES[1][1],)
    if type(k_mhz) is not int or k_mhz not in allowed:
        raise Incomplete("Recorded K frequency is outside the selected fixture")
    token = SILENT_RIDE.set(installed_mute_expected(mode, fixed, settings))
    location_token = FIXED_STATIONARY.set(fixed)
    cases_token = ALERT_CASES.set(POLICY_CASES if k_mhz == POLICY_CASES[1][1] else CASES)
    try:
        return _analyze_alert_matrix(directory, frames_factory=frames_factory)
    finally:
        FIXED_STATIONARY.reset(location_token)
        ALERT_CASES.reset(cases_token)
        SILENT_RIDE.reset(token)


def _analyze_alert_matrix(directory, *, frames_factory=None):
    from behavior_capture import RecordedFrames
    from behavior_visual import _reference
    directory = Path(directory)
    from jbv1_fixture import admit_model_copy
    fixture_proof=json.loads((directory/"jbv1"/recipe_value("PROOF_FILE", PROOF_FILE)).read_bytes())
    admit_model_copy(directory,recipe_value("FIXTURE_SUITE", FIXTURE_SUITE),fixture_proof["fixture"]["model"],loader=load_alert_model)
    proof = json.loads((directory/"jbv1"/recipe_value("PROOF_FILE", PROOF_FILE)).read_text())
    plan = json.loads((directory/"observations.json").read_text())
    if (proof.get("collection_completed") is not True or plan.get("capture_completed") is not True
            or not _exact(proof.get("identity"),plan.get("identity"))):
        raise Incomplete("broader physical analysis requires completed identity-bound collection/capture")
    prefix,phases,source_audit = _source_admission(directory,proof)
    rows = _raw_observations(directory,proof)
    native = _regrade_native(proof,rows,prefix,phases,directory=directory)
    stages = proof.get("stages",[])
    if [(stage.get("name"),stage.get("phase_index")) for stage in stages] != list(recipe_value("STAGES", STAGES)):
        raise Incomplete("broader physical evidence lacks its prescribed eight states")
    frames = (frames_factory or RecordedFrames)(directory/"camera")
    physical,topology,reference,previous_end = [],[],None,0
    for stage in stages:
        index,bounds = stage["phase_index"],stage.get("window_ns")
        if (not _bounds(bounds) or not .5*NS <= bounds[1]-bounds[0] <= 2*NS or bounds[0] < previous_end
                or bounds[0] < phases[index]["accepted_ns"]
                or (index < 6 and bounds[1] > phases[index+1]["request"]["requestedHostMonotonicNs"])):
            raise Incomplete("broader physical state falls outside its accepted source phase")
        if stage["name"] != "before_phone":
            witnesses = [row for row in rows if row["source_id"] == stage.get("app_source_id")]
            if len(witnesses) != 1 or witnesses[0]["host_bounds_ns"][1] > bounds[0]:
                raise Incomplete("physical state does not follow its actual app readback")
            if any(not _exact(witnesses[0]["fields"].get(key),value) for key,value in phase_expected(index).items()):
                raise Incomplete("physical state is bound to an unrelated app state")
        previous_end = bounds[1]
        pixels = frames.native_observations(*bounds,observe_jbv1_primary)
        output = directory/"jbv1"/(stage["name"]+"-pixels.json")
        atomic_json(output,{"stage":stage,"observations":pixels})
        if reference is None:
            reference,reason = _reference([{**row,"time_s":row["host_monotonic_ns"]/NS} for row in pixels])
            if reason:
                raise Incomplete("broader camera has no complete original idle reference: "+reason)
        active = index in (1,3,5)
        expected = None
        if index in (1,3):
            band,frequency,*_ = ALERT_CASES.get()[(index-1)//2]
            expected = {"band":band,"frequency":f"{frequency/1000:.3f}","direction":"FRONT","counter":"1","physical_muted":SILENT_RIDE.get()}
        state,rune = grade_physical_rows(pixels,expected=expected,clear=not active,reference=reference,
            laser=index == 5,badge="red" if stage["name"] == "before_phone" else "green")
        physical.append({**state,"name":stage["name"],"native_frames":len(pixels),"window_ns":bounds,"pixels_path":output.name})
        topology.append({**rune,"name":stage["name"],"native_frames":len(pixels),"window_ns":bounds,"pixels_path":output.name})
    def aggregate(values):
        return "FAIL" if "FAIL" in values else "PASS" if values and all(value == "PASS" for value in values) else "INCOMPLETE"
    visual = {"check":recipe_value("CHECKS", CHECKS)[2],"result":aggregate([row["result"] for row in physical if row["result"] != "NOT_QUALIFIED"]),
              "states":physical,"physical_laser_primary_qualified":False,"short_alert_and_latency_qualified":False}
    topo = {"check":recipe_value("CHECKS", CHECKS)[3],"result":aggregate([row["result"] for row in topology]),"states":topology,
            "scope":"complete physical proxy rune red before phone and green in every connected settled window"}
    source = {"check":recipe_value("CHECKS", CHECKS)[0],"result":"PASS","source_audit":source_audit,
              "scope":"exact accepted X/K/Laser and clear bundles; six controlled transitions; unchanged full fixture",
              "notification_acceptance_is_dut_ack":False}
    result = [source,native,visual,topo]
    atomic_json(directory/"jbv1/alerts-analysis.json",{"checks":result})
    return result


def assert_restored(runner):
    marker=Path(runner.directory)/recipe_value("RECOVERY_MARKER", RECOVERY_MARKER)
    if not marker.exists():return "not_needed"
    value=json.loads(marker.read_bytes())
    if value.get("schema")!=1 or value.get("identity")!=_identity(runner.expected):
        raise Incomplete("broader-alert source model remains unverified before app stop")
    if value.get("source_started") is True and value.get("restoration")!="verified":
        from jbv1_fixture import admit_model_copy
        directory = marker.parent
        proof = json.loads((directory/"jbv1/alerts.json").read_bytes())
        seed = admit_model_copy(directory, recipe_value("FIXTURE_SUITE", FIXTURE_SUITE), value["original_model"], loader=load_alert_model)
        replay_bytes = (directory/"jbv1/replay/behavior_replay_result.json").read_bytes()
        digest = hashlib.sha256(replay_bytes).hexdigest()
        replay = json.loads(replay_bytes)
        final_model = json.loads((directory/"jbv1/replay/detector-state.json").read_bytes())
        if (proof.get("identity") != value["identity"] or proof.get("replay_sha256") != digest
                or replay.get("graceful_stop_confirmed") is not True or replay.get("errors") != []
                or not _exact(replay.get("returncode"), 0) or not _exact(final_model, seed)
                or not _exact(proof.get("detector_before_phone"), seed)):
            raise Incomplete("Stopped broader-alert replay did not preserve its original model")
        events = replay["events"]
        anchor = proof.get("upstream_anchor_index")
        audit = audit_model(events, seed, anchor, closed=True, stopped_model_return=True)
        if not _exact(events[anchor], proof.get("upstream_anchor")):
            raise Incomplete("Stopped broader-alert replay lost its bound pre-Connect callback")
        atomic_json(directory/"jbv1/alerts-model-return.json", {
            "scope": "persisted fixture after replay exit", "replay_sha256": digest, "audit": audit})
    return "verified"
