"""A bounded two-Ka case using the existing preserving alert collector.

Identity here means band/frequency and literal table position. No track ID,
app ranking preference, timing limit, RF or audio behavior is inferred.
"""
from __future__ import annotations

from copy import deepcopy
from contextlib import contextmanager
import hashlib
import json
import math
from pathlib import Path
import re

from behavior_state import Incomplete, atomic_json
from jbv1_programming_contract import _exact

from jbv1 import observe_registered_jbv1_primary
import jbv1_alerts as collector
NS = collector.NS
PACKAGE = collector.PACKAGE
CHECKS = ("jbv1_multiple_source", "jbv1_multiple_android", "jbv1_multiple_visual",
          "jbv1_multiple_topology", "jbv1_multiple_model_return", "jbv1_android_restoration")
PROOF_FILE = "multiple-alerts.json"
STAGES = (("before_phone", 0), ("connected_clear", 0), ("single_front", 1),
          ("two_front_priority", 2), ("two_reordered", 3), ("two_rear_priority", 4),
          ("single_rear", 5), ("final_clear", 6))
SCOPE = ("settled two-Ka identities/count and observed app priority policy; independent physical primary/secondary; "
         "full proxy rune; no track-ID, ranking-preference, latency, RF or audio qualification")
FIXTURE_SUITE = "jbv1-multiple-alerts"
RECOVERY_MARKER = "jbv1-multiple-alerts-recovery.json"


def _alert(frequency, direction, bars, priority):
    return {"band":"ka", "frequencyMHz":frequency, "direction":direction,
            "strength":bars, "priority":priority}


def phase_alerts(index):
    if type(index) is not int or not 0 <= index <= 6:
        raise ValueError("multiple-alert phase must be 0..6")
    front = _alert(34700,"FRONT",6,True)
    rear = _alert(34850,"REAR",3,False)
    return deepcopy(([],[front],[front,rear],[rear,front],
                     [_alert(34850,"REAR",6,True),_alert(34700,"FRONT",3,False)],
                     [_alert(34850,"REAR",6,True)],[])[index])


def alert_scenario():
    return {"band":"ka", "frequencyMHz":34700, "samples":[
        {"offsetSeconds":index/3,"phaseIndex":index//360,"muteState":"off",
         "alerts":phase_alerts(index//360)} for index in range(2520)]}


def phase_expected(index):
    rows = phase_alerts(index)
    expected = {"screen":"v1","connected":True,"mode":"L"}
    if not rows:
        return {**expected,"primary_idle_observed":True,"primary_idle_label":"L"}
    # The chosen app policy may rank the two rows differently. It is observed,
    # never set or filled from the source's priority bit.
    return {**expected,"has_alert":True,"band":"ka","counter":str(len(rows)),
            "frequency_kind":"numeric_radar"}


_read_base = collector.read_alert_fields.__wrapped__
_grade_base = collector.grade_android_phase.__wrapped__


def read_alert_fields(snapshot):
    fields = _read_base(snapshot)
    fields["visible_table_frequency_texts"] = [node.text for node in snapshot.nodes
        if collector._selector("tvFreq",visible=True).matches(node)]
    return fields


def grade_android_phase(records, index, *, start_ns, deadline_ns, observed_until_ns=None):
    with _collector_case():
        result = _grade_base(records,index,start_ns=start_ns,deadline_ns=deadline_ns,
                             observed_until_ns=observed_until_ns)
    alerts = phase_alerts(index)
    if not alerts:
        return result
    if result["result"] != "PASS":
        return result
    horizon = min(deadline_ns,observed_until_ns) if type(observed_until_ns) is int else deadline_ns
    permitted = {f"{row['frequencyMHz']/1000:.3f}" for row in alerts}
    expected = phase_expected(index)
    eligible = [row for row in records if row["host_bounds_ns"][0] >= start_ns
                and row["host_bounds_ns"][1] <= horizon
                and all(_exact(row["fields"].get(key),value) for key,value in expected.items())
                and not expected.keys() & row.get("field_errors",{}).keys()]
    witnesses = [row for row in eligible if row["fields"].get("frequency") in permitted
                 and row["fields"].get("primary_label") == row["fields"].get("frequency")
                 and not {"frequency","primary_label"} & row.get("field_errors",{}).keys()]
    if not witnesses:
        return {**result,"result":"INCOMPLETE","reason":"fresh app primary is not a positively captured active identity",
                "witness":None,"finding_kind":"configuration_or_unqualified_UI"}
    witness = witnesses[0]
    priority = next(row for row in alerts if row["priority"])
    actual = witness["fields"]["frequency"]
    return {**result,"witness":witness,"active_identities":sorted(permitted),
            "source_priority_frequency":f"{priority['frequencyMHz']/1000:.3f}",
            "observed_app_primary_frequency":actual,
            "app_primary_matches_source_priority":actual == f"{priority['frequencyMHz']/1000:.3f}",
            "app_ranking_preference_qualified":False,"native_secondary_identity_qualified":False,
            "table_history_is_active_identity_oracle":False}


def phase_packets(index):
    alerts = phase_alerts(index)
    strength = {3:0x9A,6:0xAF}
    packets = []
    for ordinal,row in enumerate(alerts,1):
        raw,frequency = strength[row["strength"]],row["frequencyMHz"]
        rear = row["direction"] == "REAR"
        packets.append(collector._frame(0x43,[(ordinal<<4)|len(alerts),frequency>>8,frequency&255,
            0 if rear else raw,raw if rear else 0,(0x80 if rear else 0x20)|2,0x80 if row["priority"] else 0]))
    if alerts:
        priority = next(row for row in alerts if row["priority"])
        direction = 0x80 if priority["direction"] == "REAR" else 0x20
        counter = {1:0x06,2:0x5B}[len(alerts)]
        display = [counter,counter,(1<<priority["strength"])-1,direction|2,direction|2,12,12,0x40]
    else:
        packets.append(collector._frame(0x43,[0]*7))
        display = [0x38,0x38,0,0,0,12,12,0x40]
    return (*packets,collector._frame(0x31,display))


def _expected_alerts(index, *, resolved=False):
    return [{"band":row["band"],"bandMask":2,"frequencyMHz":row["frequencyMHz"],
             "strength" if resolved else "bars":row["strength"],"direction":row["direction"],
             **({"directionMask":0x80 if row["direction"] == "REAR" else 0x20} if resolved else {}),
             "priority":row["priority"],"junk":False} for row in phase_alerts(index)]


def accepted_alert_phase(events, index, *, stimulus_sequence=None):
    previous = {"notification_requested":(0,0),"notification_accepted":(0,0)}
    for row in events:
        if row.get("state") in previous:
            old_seq,old_time = previous[row["state"]]
            seq,stamp = row.get("globalTxSequence"),row.get("hostMonotonicNs")
            if type(seq) is not int or seq <= old_seq or type(stamp) is not int or stamp <= 0 or stamp < old_time:
                raise Incomplete("multiple-alert notification order/clock is inadmissible")
            previous[row["state"]] = seq,stamp
    alerts,packets = _expected_alerts(index),phase_packets(index)
    for source_index,source in enumerate(events):
        if (source.get("state") != "stimulus_requested" or source.get("expected",{}).get("phase") != f"external_{index}"
                or (stimulus_sequence is not None and source.get("stimulusSequence") != stimulus_sequence)):
            continue
        declared = source.get("expected",{})
        actual = declared.get("alerts")
        if not isinstance(actual,list):
            raise Incomplete("multiple-alert source has no actual projected rows")
        observed = [{key:row.get(key) for key in (alerts[0] if alerts else {})} for row in actual]
        if (not _exact(observed,alerts)
                or any(row.get("photoType") is not None and (type(row["photoType"]) is not int or row["photoType"] != 0) for row in actual)
                or any(not _exact(declared.get(key),value) for key,value in {
                    "muted":False,"displayOn":True,"modeChar":"L","mainVolume":4,"muteVolume":0,
                    "arrowBlink":False,"bandBlink":False,"bogeyCounterBlink":False}.items())):
            raise Incomplete("multiple-alert source rows or policy differ from the selected fixture")
        when,seq,source_id = source.get("requestedHostMonotonicNs"),source.get("stimulusSequence"),source.get("sourceIndex")
        if (type(when) is not int or when <= 0 or type(seq) is not int or seq <= 0
                or type(source_id) is not int or not index*360 <= source_id < (index+1)*360
                or type(source.get("replayOffsetSeconds")) not in (int,float)
                or not math.isfinite(source["replayOffsetSeconds"])
                or abs(source["replayOffsetSeconds"]-source_id/3)>1e-6):
            raise Incomplete("multiple-alert source index/offset/clock changed")
        notices = source.get("notifications")
        if not isinstance(notices,list) or len(notices) != len(packets):
            raise Incomplete("multiple-alert bundle omits table rows or display")
        bundle,last_global,last_requested,last_accepted = [],0,when,when
        for ordinal,(notice,packet) in enumerate(zip(notices,packets)):
            table = ordinal < len(packets)-1
            if (notice.get("ordinal") != ordinal or notice.get("channel") != "display_short"
                    or notice.get("kind") != ("alert_row" if table else "display_frame")
                    or notice.get("bytesHex") != packet.hex().upper()
                    or (table and (notice.get("alertRowIndex") != (ordinal+1 if alerts else 0)
                        or notice.get("alertRowCount") != len(alerts)))):
                raise Incomplete("multiple-alert packet plan is not literal ordered table-then-display")
            tagged = [row for row in events if row.get("state") == "notification_accepted"
                      and row.get("stimulusSequence") == seq and row.get("emissionOrdinal") == ordinal]
            if not tagged:
                break
            if len(tagged) != 1:
                raise Incomplete("multiple-alert emission was accepted more than once")
            accepted = tagged[0]
            requested = [row for row in events if row.get("state") == "notification_requested"
                         and row.get("globalTxSequence") == accepted.get("globalTxSequence")]
            if len(requested) != 1:
                raise Incomplete("multiple-alert acceptance lacks one actual queued packet")
            queued = requested[0]
            if (events.index(queued) <= source_index or events.index(accepted) <= events.index(queued)
                    or accepted.get("globalTxSequence",0) <= last_global
                    or accepted.get("hostMonotonicNs",0) < queued.get("hostMonotonicNs",0)
                    or queued.get("hostMonotonicNs",0) < last_requested
                    or accepted.get("hostMonotonicNs",0) < last_accepted):
                raise Incomplete("multiple-alert table/display actual queue order changed")
            for row in (queued,accepted):
                if (row.get("stimulusSequence") != seq or row.get("emissionOrdinal") != ordinal
                        or row.get("characteristic") != "B2CE" or row.get("payloadHex") != packet.hex().upper()
                        or row.get("payloadSha256") != hashlib.sha256(packet).hexdigest()):
                    raise Incomplete("multiple-alert accepted bytes/hash differ from the source plan")
            bundle.append(accepted)
            last_global = accepted["globalTxSequence"]
            last_requested,last_accepted = queued["hostMonotonicNs"],accepted["hostMonotonicNs"]
        else:
            return {"phase_index":index,"request":source,"accepted_bundle":bundle,"accepted_ns":last_accepted,
                    "expected":phase_expected(index),"notification_acceptance_is_dut_ack":False}
    return None


def _scenario(path, events):
    raw = Path(path).read_bytes()
    if len(raw) > 8_000_000:
        raise Incomplete("multiple-alert resolved scenario exceeds its bound")
    document = json.loads(raw)
    digest = hashlib.sha256(raw).hexdigest()
    samples = document.get("samples")
    resolved = [row for row in events if row.get("state") == "scenario_resolved"]
    configured = [row for row in events if row.get("state") == "configured"]
    if (document.get("schemaVersion") != 2 or document.get("origin") != "external"
            or not isinstance(samples,list) or len(samples) != 2520 or len(resolved) != len(configured) or len(resolved) != 1
            or resolved[0].get("sha256") != digest or configured[0].get("scenarioSha256") != digest
            or resolved[0].get("sampleCount") != len(samples) or configured[0].get("totalSamples") != len(samples)
            or resolved[0].get("byteCount") != len(raw) or resolved[0].get("origin") != configured[0].get("scenarioOrigin")
            or configured[0].get("blinkProfile") != "steady"):
        raise Incomplete("multiple-alert complete resolved preset identity changed")
    for index,row in enumerate(samples):
        if (type(row.get("sourceIndex")) is not int or row["sourceIndex"] != index
                or type(row.get("offsetSeconds")) not in (int,float) or not math.isfinite(row["offsetSeconds"])
                or abs(row["offsetSeconds"]-index/3)>1e-6
                or row.get("phase") != f"external_{index//360}" or row.get("muted") is not False
                or row.get("scenarioArrowBlink") is not False
                or not _exact(row.get("alerts"),_expected_alerts(index//360,resolved=True))
                or row.get("detectorVolume") is not None or row.get("detectorMode") is not None):
            raise Incomplete("multiple-alert resolved row/identity/order differs from the authored seven phases")
    return digest


def observe_multiple(rgb, registration):
    from read_replay_fields import read_pixels, registered_pixels
    pixels = registered_pixels(rgb,registration)
    primary = observe_registered_jbv1_primary(pixels)
    secondary = read_pixels(pixels)
    return {**primary,"cards":secondary["cards"],"card_activity_pixels":secondary["cardActivityPixels"]}


def grade_cards(rows, index):
    alerts = phase_alerts(index)
    expected = [(f"{row['frequencyMHz']/1000:.3f}",row["direction"]) for row in alerts if not row["priority"]]
    result = "PASS"
    for row in rows:
        cards = row.get("cards")
        if not isinstance(cards,(list,tuple)) or len(cards) != 2:
            if result != "FAIL":
                result = "INCOMPLETE"
            continue
        for slot,card in enumerate(cards):
            if not isinstance(card,(list,tuple)) or len(card) != 3 or type(card[0]) is not bool:
                result = "INCOMPLETE" if result != "FAIL" else result
            elif slot < len(expected):
                if card[0] is True and card[1] is not None and card[2] is not None:
                    if not _exact(list(card[1:]),list(expected[slot])):
                        result = "FAIL"
                elif result != "FAIL":
                    result = "INCOMPLETE"
            elif card[0] is True:
                result = "FAIL" if card[1] is not None and card[2] is not None else "INCOMPLETE" if result != "FAIL" else result
            elif any(value is not None for value in card[1:]) and result != "FAIL":
                result = "INCOMPLETE"
    return {"result":result if rows else "INCOMPLETE","expected_secondary":expected,
            "scope":"independently decoded complete secondary frequency/direction and empty unused slots"}


def _analyze_multiple_alerts(directory, *, frames_factory=None, admitted_proof=None):
    from behavior_capture import RecordedFrames
    from behavior_visual import _reference
    directory = Path(directory)
    proof = admitted_proof if admitted_proof is not None else json.loads((directory/"jbv1"/PROOF_FILE).read_text())
    plan = json.loads((directory/"observations.json").read_text())
    if (proof.get("collection_completed") is not True or plan.get("capture_completed") is not True
            or not _exact(proof.get("identity"),plan.get("identity"))):
        raise Incomplete("multiple-alert analysis requires complete identity-bound collection/capture")
    from jbv1_fixture import admit_model_copy
    admit_model_copy(directory, FIXTURE_SUITE, proof.get("fixture", {}).get("model"), loader=load_multiple_model)
    prefix,phases,audit = collector._source_admission(directory,proof)
    rows = collector._raw_observations(directory,proof)
    native = collector._regrade_native(proof,rows,prefix,phases,directory=directory)
    stages = proof.get("stages",[])
    if [(row.get("name"),row.get("phase_index")) for row in stages] != list(STAGES):
        raise Incomplete("multiple-alert physical states differ from the prescribed phases")
    frames = (frames_factory or RecordedFrames)(directory/"camera")
    physical,topology,reference,previous_end = [],[],None,0
    for stage in stages:
        index,bounds = stage["phase_index"],stage.get("window_ns")
        if (not collector._bounds(bounds) or not .5*NS <= bounds[1]-bounds[0] <= 2*NS or bounds[0] < previous_end
                or bounds[0] < phases[index]["accepted_ns"]
                or (index < 6 and bounds[1] > phases[index+1]["request"]["requestedHostMonotonicNs"])):
            raise Incomplete("multiple-alert camera window is outside its accepted source phase")
        if stage["name"] != "before_phone":
            witness = [row for row in rows if row["source_id"] == stage.get("app_source_id")]
            if (len(witness) != 1 or witness[0]["host_bounds_ns"][1] > bounds[0]
                    or any(not _exact(witness[0]["fields"].get(key),value) for key,value in phase_expected(index).items())):
                raise Incomplete("multiple-alert physical state lacks its preceding independent app witness")
        previous_end = bounds[1]
        pixels = frames.native_observations(*bounds,observe_multiple)
        output = directory/"jbv1"/(stage["name"]+"-pixels.json")
        atomic_json(output,{"stage":stage,"observations":pixels})
        if reference is None:
            reference,reason = _reference([{**row,"time_s":row["host_monotonic_ns"]/NS} for row in pixels])
            if reason:
                raise Incomplete("multiple-alert complete idle reference absent: "+reason)
        alerts = phase_alerts(index)
        priority = next((row for row in alerts if row["priority"]),None)
        expected = ({"band":"ka","frequency":f"{priority['frequencyMHz']/1000:.3f}",
                     "direction":priority["direction"],"counter":str(len(alerts)),"physical_muted":False}
                    if priority else None)
        primary,rune = collector.grade_physical_rows(pixels,expected=expected,clear=not alerts,reference=reference,
            badge="red" if stage["name"] == "before_phone" else "green")
        secondary = grade_cards(pixels,index)
        value = "FAIL" if "FAIL" in (primary["result"],secondary["result"]) else "PASS" if primary["result"] == secondary["result"] == "PASS" else "INCOMPLETE"
        physical.append({"result":value,"name":stage["name"],"native_frames":len(pixels),"window_ns":bounds,
                         "primary":primary,"secondary":secondary,"pixels_path":output.name})
        topology.append({**rune,"name":stage["name"],"native_frames":len(pixels),"window_ns":bounds,"pixels_path":output.name})
    def aggregate(values):
        return "FAIL" if "FAIL" in values else "PASS" if values and all(value == "PASS" for value in values) else "INCOMPLETE"
    result = [{"check":CHECKS[0],"result":"PASS","source_audit":audit,
               "scope":"complete ordered two-row bundles, priority handoff and removal; six controls; full unchanged fixture",
               "notification_acceptance_is_dut_ack":False},native,
              {"check":CHECKS[2],"result":aggregate([row["result"] for row in physical]),"states":physical,
               "scope":"all retained settled primary/secondary exposures; no timing/track-ID claim"},
              {"check":CHECKS[3],"result":aggregate([row["result"] for row in topology]),"states":topology}]
    atomic_json(directory/"jbv1/multiple-alerts-analysis.json",{"checks":result})
    return result


@contextmanager
def _collector_case():
    """Keep the selected recipe local to this operation's execution context."""
    names = ("CHECKS", "PROOF_FILE", "STAGES", "SCOPE", "FIXTURE_SUITE", "RECOVERY_MARKER",
             "phase_expected", "alert_scenario", "read_alert_fields", "grade_android_phase",
             "phase_packets", "accepted_alert_phase", "_scenario")
    with collector.recipe_override({name: globals()[name] for name in names}):
        yield


def load_multiple_model(value, *, expected_sha256=None):
    return collector.load_alert_model(value, expected_sha256=expected_sha256)


def run_multiple_alerts(runner):
    with _collector_case():
        return collector.run_alert_matrix(runner)


@contextmanager
def _recorded_analysis_context(directory):
    """Use the retained package admission and validated location for regrade."""
    from jbv1 import RECOVERY_FILE, SELECTED_APP_BUILD, SUPPORTED_CORE_PACKAGES
    from jbv1_location import FIXED_STATIONARY, GPS_FIXTURE
    directory = Path(directory)
    proof_path = directory / "jbv1" / PROOF_FILE
    admission_path = directory / RECOVERY_FILE
    if proof_path.is_symlink() or admission_path.is_symlink():
        raise Incomplete("Multiple-alert app admission cannot redirect outside its capture")
    proof = json.loads(proof_path.read_text())
    if not admission_path.is_file():
        raise Incomplete("Multiple-alert capture lacks its recorded app admission")
    admission = json.loads(admission_path.read_text())
    if not isinstance(proof, dict) or not isinstance(admission, dict):
        raise Incomplete("Multiple-alert app admission is not a record")
    build = (admission.get("version_name"), admission.get("version_code"))
    if (type(admission.get("schema")) is not int or admission["schema"] != 1
            or admission.get("package") != PACKAGE or not all(isinstance(value, str) for value in build)
            or build not in SUPPORTED_CORE_PACKAGES
            or proof.get("app_version") != build[0]
            or not isinstance(proof.get("identity"), dict)
            or not all(isinstance(proof["identity"].get(key), str) and proof["identity"][key] for key in ("git", "image"))
            or not _exact(admission.get("identity"), proof.get("identity"))):
        raise Incomplete("Multiple-alert package/build differs from its supported recorded admission")
    observer = admission.get("observer_apk_sha256")
    observations = proof.get("android_observations")
    if (admission.get("observation_backend") != "observer"
            or not isinstance(admission.get("boot_id"), str) or not admission["boot_id"]
            or not isinstance(observer, str) or re.fullmatch(r"[0-9a-f]{64}", observer) is None
            or not isinstance(observations, list) or not observations
            or any(not isinstance(row, dict) or row.get("boot_id") != admission["boot_id"] or row.get("package") != PACKAGE
                   or row.get("observer_apk_sha256") != observer for row in observations)):
        raise Incomplete("Multiple-alert raw observations differ from their admitted app/observer boot")
    fixed = "fixed_location" in proof
    if fixed and not _exact(proof["fixed_location"], GPS_FIXTURE):
        raise Incomplete("Multiple-alert capture has an unknown fixed location")
    if proof.get("alert_policy") is not None:
        raise Incomplete("Multiple-alert capture declares an unqualified installed-app policy")
    build_token = SELECTED_APP_BUILD.set(build)
    location_token = FIXED_STATIONARY.set(fixed)
    silence_token = collector.SILENT_RIDE.set(False)
    cases_token = collector.ALERT_CASES.set(collector.CASES)
    try:
        yield proof
    finally:
        collector.ALERT_CASES.reset(cases_token)
        collector.SILENT_RIDE.reset(silence_token)
        FIXED_STATIONARY.reset(location_token)
        SELECTED_APP_BUILD.reset(build_token)


def analyze_multiple_alerts(directory, *, frames_factory=None):
    with _recorded_analysis_context(directory) as proof, _collector_case():
        return _analyze_multiple_alerts(directory, frames_factory=frames_factory, admitted_proof=proof)


def assert_restored(runner):
    with _collector_case():
        return collector.assert_restored(runner)
