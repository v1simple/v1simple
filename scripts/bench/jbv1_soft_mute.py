"""Popup mute followed by actual clear/new-alert policy unmute in JBV1.

The caller owns the existing replay, rig, Android session and camera. Policy
stimuli are not app gestures; a recovery-only fixture reset cannot qualify 35.
"""
from __future__ import annotations
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import time
from types import SimpleNamespace

from android import Selector, parse_ui
from behavior_state import BehaviorFailure, Incomplete, atomic_json
from jbv1 import (PACKAGE, _admit, _bounds, _pump, _read_v1_nodes, _require_pass, _same,
                  _wait_app, accepted_phase, display_feedback, grade_state)
from jbv1_controls import _command_valid, _volume_model, grade_soft_mute_control

RECOVERY_FILE = "jbv1-soft-mute-recovery.json"
CHECK = "jbv1_soft_mute"
VISUAL_CHECK = "jbv1_soft_mute_visual"
USER_MUTE_TEXTS = frozenset(("User Mute", "Muted until new", "Muted until clear"))
USER_FIELDS = ("user_muted", "user_mute_text", "user_mute_visible")
WINDOW_NS = 1_200_000_000
SCOPE = "popup 34; clear then new eligible Ka policy 35; no manual undo claim"


def read_soft_mute_fields(snapshot):
    """Read the actual memo, retaining unknown/hidden text without inference."""
    nodes = [node for node in snapshot.nodes if node.package == PACKAGE
             and node.resource_id == PACKAGE+":id/tvPriorityMute"]
    value, text, visible = None, None, None
    if len(nodes) == 1:
        text, visible = nodes[0].text, nodes[0].visible
        if text == "" and visible is False:
            value = False
        elif text in USER_MUTE_TEXTS and visible is True:
            value = True
    return {"user_muted": value, "user_mute_text": text, "user_mute_visible": visible}


def _selector(resource, **attributes):
    return Selector(package=PACKAGE, resource_id=PACKAGE+":id/"+resource, visible=True, **attributes)


def _owned_on_event(events, intent, model, generation):
    action = intent.get("action", {})
    receipt = action.get("control_receipt") or {}
    target = receipt.get("target_resource_id", action.get("target", {}).get("resource_id"))
    if (intent.get("muted") is not True or not _bounds(action.get("host_bounds_ns"))
            or action.get("input_method") != "validated_window_touch" or action.get("value") is not True
            or receipt.get("action_attempted") in (False, "false") or target != PACKAGE+":id/rl"
            or type(intent.get("pending_ns")) is not int or type(intent.get("event_start_count")) is not int):
        return None
    for event in events[intent["event_start_count"]:]:
        when = event.get("hostMonotonicNs")
        if (event.get("state") == "detector_command" and type(when) is int
                and when >= max(intent["pending_ns"], action["host_bounds_ns"][0])
                and event.get("transportGeneration") == generation and _same(event.get("modelState"), model)
                and _command_valid(event, 0x34, b"")):
            return event
    return None


def _known(records):
    return [row for row in records if type(row.get("fields", {}).get("user_muted")) is bool
            and not set(USER_FIELDS) & row.get("field_errors", {}).keys()]


def grade_soft_mute_round_trip(before, action, events, after, *, muted=True, original_model,
                               deadline_ns, observed_until_ns=None):
    """Qualify only the demonstrated popup ON gesture, never manual undo."""
    if muted is not True:
        raise ValueError("manual OFF is not supported by this installed app adapter")
    result = grade_soft_mute_control(events, action, original_model, muted=True, deadline_ns=deadline_ns)
    result["check"] = CHECK
    if result["result"] != "PASS":
        return result
    receipt = action.get("control_receipt") or {}
    fields = before.get("fields", {})
    if (action.get("input_method") != "validated_window_touch" or action.get("value") is not True
            or receipt.get("control_action") != "validated_window_touch" or receipt.get("target_role") != "popup"
            or receipt.get("target_package") != PACKAGE or receipt.get("target_resource_id") != PACKAGE+":id/rl"
            or any(receipt.get(key) is not True for key in ("response_admitted", "action_attempted", "accepted"))
            or before.get("package") != PACKAGE
            or _admit([before],session_id=before.get("session_id"),boot_id=before.get("boot_id"),package=PACKAGE)
            or _admit(after,session_id=before.get("session_id"),boot_id=before.get("boot_id"),package=PACKAGE)
            or any(before.get(key) != action.get(key) for key in ("session_id", "boot_id"))
            or before["host_bounds_ns"][1] > action["host_bounds_ns"][0]
            or fields.get("user_muted") is not False or fields.get("band") != "ka"
            or fields.get("frequency") != "34.700" or fields.get("connected") is not True
            or fields.get("screen") != "v1" or fields.get("has_alert") is not True):
        return {**result, "result":"INCOMPLETE", "reason":"popup ON lacks its admitted native input and fresh original Ka baseline"}
    start = max(action["host_bounds_ns"][1], result["returned_mute_feedback"]["event"]["hostMonotonicNs"])
    app = grade_state(_known(after), {"screen":"v1", "connected":True, "has_alert":True,
        "band":"ka", "frequency":"34.700", "user_muted":True},
        session_id=before["session_id"], boot_id=before["boot_id"], package=PACKAGE,
        start_ns=start, deadline_ns=deadline_ns, observed_until_ns=observed_until_ns, check=CHECK)
    return {**result, "result":app["result"], "app_readback":app, "reason":app.get("reason")}


def _scenario(path, events):
    raw = Path(path).read_bytes()
    if len(raw) > 8_000_000:
        raise Incomplete("soft policy resolved scenario exceeds its read bound")
    doc = json.loads(raw)
    samples = doc.get("samples", [])
    digest = hashlib.sha256(raw).hexdigest()
    resolved = [row for row in events if row.get("state") == "scenario_resolved"]
    configured = [row for row in events if row.get("state") == "configured"]
    if (doc.get("schemaVersion") != 2 or not isinstance(samples, list) or not 4 <= len(samples) <= 10000
            or len(resolved) != 1 or len(configured) != 1
            or resolved[0].get("sha256") != digest or configured[0].get("scenarioSha256") != digest
            or resolved[0].get("byteCount") != len(raw) or resolved[0].get("sampleCount") != len(samples)
            or configured[0].get("totalSamples") != len(samples)
            or resolved[0].get("origin") != doc.get("origin") or configured[0].get("scenarioOrigin") != doc.get("origin")
            or configured[0].get("blinkProfile") != "steady"
            or any(type(row.get("sourceIndex")) is not int or row["sourceIndex"] != index
                   or row.get("muted") is not False or row.get("detectorVolume") is not None
                   or row.get("detectorMode") is not None for index, row in enumerate(samples))):
        raise Incomplete("soft policy scenario identity or unchanged authored mute/model state is unproven")
    return doc, digest


def _phases(events, controls, clear_phase, new_phase, document, pending_ns):
    phases = []
    for index, supplied in ((2, clear_phase), (3, new_phase)):
        actual = accepted_phase(events, index)
        control = supplied.get("control", {})
        if actual is None or not _same({key:supplied.get(key) for key in actual}, actual):
            raise Incomplete("soft policy phase does not match its actual complete accepted bundle")
        bounds = [control.get("request_before_ns"), control.get("request_after_ns")]
        request = actual["request"]
        source = request.get("sourceIndex")
        previous = ([row for row in events[:control.get("after_event_index", 0)]
                     if row.get("state") == "stimulus_requested"]
                    if type(control.get("after_event_index")) is int else [])
        if (sum(_same(control, row) for row in controls) != 1 or not _bounds(bounds)
                or control.get("control") != "next_change" or type(control.get("control_sequence")) is not int
                or control["control_sequence"] != index or control.get("from_phase") != f"external_{index-1}"
                or control.get("expected_phase") != f"external_{index}" or bounds[0] < pending_ns
                or type(control.get("after_event_index")) is not int or not 0 <= control["after_event_index"] < len(events)
                or events.index(request) < control["after_event_index"]
                or not previous or previous[-1].get("expected", {}).get("phase") != f"external_{index-1}"
                or previous[-1].get("stimulusSequence") != control.get("after_stimulus_sequence")
                or type(control.get("after_stimulus_sequence")) is not int
                or request.get("stimulusSequence", 0) <= control["after_stimulus_sequence"]
                or request["requestedHostMonotonicNs"] < bounds[0]
                or type(source) is not int or not 0 <= source < len(document["samples"])):
            raise Incomplete("soft policy source control is missing, stale, reordered or outside its recorded intent")
        sample = document["samples"][source]
        alerts = sample.get("alerts", [])
        expected_alerts = request.get("expected", {}).get("alerts", [])
        if (sample.get("phase") != f"external_{index}"
                or bool(alerts) != (index == 3) or len(alerts) != len(expected_alerts)
                or any(any(not _same(a.get(key), b.get(key)) for key in ("band", "frequencyMHz", "direction"))
                       for a, b in zip(alerts, expected_alerts))):
            raise Incomplete("soft policy source projection differs from its resolved authored input")
        phases.append(actual)
    clear, new = phases
    if (clear_phase["control"]["request_after_ns"] > new_phase["control"]["request_before_ns"]
            or clear["accepted_ns"] >= new["request"]["requestedHostMonotonicNs"]):
        raise Incomplete("soft policy clear and new alert were not separately ordered and delivered")
    return phases


def grade_policy_unmute(events, observations, intent, on_intent, original_model, *, controls,
                        clear_phase, new_phase, scenario_path, deadline_ns, observed_until_ns=None):
    """Prove policy OFF from two actual authored controls, without a UI action."""
    base = {"check":CHECK, "result":"INCOMPLETE", "scope":SCOPE, "manual_undo_qualified":False}
    try:
        doc, digest = _scenario(scenario_path, events)
        if digest != intent.get("scenario_sha256") or deadline_ns > intent.get("response_deadline_ns", 0):
            raise Incomplete("soft policy source or original response deadline changed")
        clear, new = _phases(events, controls, clear_phase, new_phase, doc, intent["pending_ns"])
    except Incomplete as exc:
        return {**base, "reason":str(exc)}
    before = intent["before_ui"]
    action = {"session_id":before["session_id"], "boot_id":before["boot_id"], "kind":"esp_policy_unmute", "value":False,
        "input_method":"authored_policy_stimulus", "source_id":before["source_id"],
        "host_bounds_ns":[clear_phase["control"]["request_before_ns"],new_phase["control"]["request_after_ns"]],
        "controls":[deepcopy(clear_phase["control"]),deepcopy(new_phase["control"])], "scenario_sha256":digest}
    base["action"] = action
    if (before.get("fields", {}).get("user_muted") is not True
            or before["host_bounds_ns"][1] > action["host_bounds_ns"][0]
            or _admit(observations, session_id=before["session_id"], boot_id=before["boot_id"], package=PACKAGE)):
        return {**base, "reason":"policy intent lacks its original same-session user-muted UI"}
    on = _owned_on_event(events, on_intent, original_model, intent["generation"])
    if on is None:
        return {**base, "reason":"policy OFF has no actual owned popup ON callback"}
    commands = [row for row in events if row.get("state") == "detector_command"
                and type(row.get("hostMonotonicNs")) is int and on["hostMonotonicNs"] < row["hostMonotonicNs"] <= deadline_ns]
    sequence, when = on.get("commandSequence"), on["hostMonotonicNs"]
    for command in commands:
        if (type(sequence) is not int or type(command.get("commandSequence")) is not int
                or command["commandSequence"] <= sequence or command["hostMonotonicNs"] < when
                or type(command.get("transportGeneration")) is not int
                or command["transportGeneration"] != intent["generation"]):
            return {**base, "reason":"policy callback sequence, clock or upstream generation changed"}
        if not _same(command.get("modelState"), original_model) or command.get("commandID") == 0x39:
            return {**base, "result":"FAIL", "reason":"policy control changed current, saved or unrelated detector state"}
        sequence, when = command["commandSequence"], command["hostMonotonicNs"]
    offs = [row for row in commands if row.get("commandID") == 0x35]
    if any(not _command_valid(row, 0x35, b"") for row in offs):
        return {**base, "result":"FAIL", "reason":"actual policy OFF was rejected or malformed"}
    feedback = display_feedback(events, after_ns=on["hostMonotonicNs"]+1, before_ns=deadline_ns)
    first_off = offs[0]["hostMonotonicNs"] if offs else deadline_ns+1
    if any(row["muted"] is False and row["event"]["hostMonotonicNs"] < first_off for row in feedback):
        return {**base, "result":"FAIL", "reason":"fixture reported unmuted before any actual app OFF command"}
    if any(row["hostMonotonicNs"] < clear["accepted_bundle"][0]["hostMonotonicNs"] for row in offs):
        return {**base, "result":"FAIL", "reason":"OFF preceded its actual clear policy stimulus"}
    if not offs:
        return {**base, "reason":"no actual policy 35 callback within the original intent deadline"}
    wire = grade_soft_mute_control(events, action, original_model, muted=False, deadline_ns=deadline_ns)
    if wire["result"] != "PASS":
        return {**base, "result":wire["result"], "wire":wire, "reason":wire.get("reason")}
    reply = wire["returned_mute_feedback"]["event"]
    start = max(action["host_bounds_ns"][1],new["accepted_ns"],reply["hostMonotonicNs"])
    if start > deadline_ns:
        return {**base, "reason":"fresh policy input/readback exceeded the original deadline"}
    app = grade_state(_known(observations), {"screen":"v1", "connected":True, "has_alert":True,
        "band":"ka", "frequency":"34.850", "user_muted":False}, session_id=before["session_id"],
        boot_id=before["boot_id"], package=PACKAGE, start_ns=start, deadline_ns=deadline_ns,
        observed_until_ns=observed_until_ns, check=CHECK)
    interval = ("during_clear_delivery" if first_off < clear["accepted_ns"] else
        "after_clear_before_new_request" if first_off < new["request"]["requestedHostMonotonicNs"] else
        "during_new_delivery" if first_off < new["accepted_ns"] else "after_new_bundle_accepted")
    return {**base, "result":app["result"], "wire":wire, "app_readback":app,
        "off_observed_interval":interval,"off_interval_scope":"host callback relation; no internal app cause assertion",
        "reason":app.get("reason"), "returned_mute_feedback":wire["returned_mute_feedback"], "upstream_commands":offs}


class _SoftMute:
    def __init__(self, runner, driver, proof, model, *, resume=False):
        self.runner,self.driver,self.proof = runner,driver,proof
        self.original = _volume_model(model)
        self.path = Path(runner.directory)/RECOVERY_FILE
        self.proof_path = Path(runner.directory)/"jbv1"/"soft-mute.json"
        self.scenario_path = Path(runner.replay.out_dir)/"replay_scenario.json"
        if resume:
            self.data = json.loads(self.path.read_text())
            binding = self.data.get("binding", {})
            if (binding.get("identity") != proof.get("identity") or binding.get("session_id") != driver.session_id
                    or binding.get("boot_id") != driver.boot_id or not _same(self.data.get("original_model"),self.original)):
                raise Incomplete("soft policy recovery belongs to another admitted session")
        else:
            if self.path.exists() or self.proof_path.exists():
                raise Incomplete("soft mute ownership already exists")
            _pump(runner)
            callbacks = [(i,row) for i,row in enumerate(runner.replay.events) if row.get("state") == "detector_command"]
            if not callbacks or not _same(callbacks[-1][1].get("modelState"),self.original):
                raise Incomplete("soft mute lacks its actual complete original model callback")
            index,source = callbacks[-1]
            if type(source.get("transportGeneration")) is not int:
                raise Incomplete("soft mute lacks its actual upstream generation")
            _,digest = _scenario(self.scenario_path,runner.replay.events)
            self.data = {"schema":2, "case":"clear_then_new_ka_policy", "scope":SCOPE,
                "binding":{"identity":deepcopy(proof.get("identity")), "session_id":driver.session_id,
                    "boot_id":driver.boot_id,"generation":source["transportGeneration"]},
                "original_model":deepcopy(self.original),"original_callback":deepcopy(source),"anchor_index":index,
                "scenario_sha256":digest,"intents":[],"windows":[],"collection_completed":False,"restoration":"required"}
            self.save()
    def save(self):
        self.data["observations"] = deepcopy(self.driver.observations)
        self.proof["soft_mute"] = deepcopy(self.data)
        atomic_json(self.path,self.data);atomic_json(self.proof_path,self.data)
    def current(self):
        _pump(self.runner)
        for row in self.runner.replay.events[self.data["anchor_index"]+1:]:
            if ((row.get("state") == "session_transport" and row.get("active") is False)
                    or (row.get("state") == "detector_command" and (row.get("transportGeneration") != self.data["binding"]["generation"]
                        or not _same(row.get("modelState"),self.original) or row.get("commandID") == 0x39))):
                raise Incomplete("soft policy current/saved/model/session ownership changed")
        feedback = display_feedback(self.runner.replay.events,after_ns=1,before_ns=time.monotonic_ns())
        if not feedback or (feedback[-1]["main_volume"],feedback[-1]["mute_volume"]) != (self.original["mainVolume"],self.original["mutedVolume"]):
            raise Incomplete("soft policy lacks returned original current volumes")
        return feedback[-1]
    def capture(self,muted,label,*,frequency="34.700"):
        self.current()
        result = _wait_app(self.runner,self.driver,{"screen":"v1","connected":True,"has_alert":True,
            "band":"ka","frequency":frequency,"user_muted":muted},start_ns=time.monotonic_ns(),label=label)
        return result["witness"]
    def hold(self,name,gate,phase_index):
        self.runner.wait(1.4);feedback=self.current();end=time.monotonic_ns()
        phase=accepted_phase(self.runner.replay.events,phase_index)
        latest=[row for row in self.runner.replay.events if row.get("state")=="stimulus_requested"]
        if (not phase or not latest or latest[-1].get("expected",{}).get("phase") != f"external_{phase_index}"
                or end-WINDOW_NS < max(phase["accepted_ns"],gate["host_bounds_ns"][1])
                or feedback["muted"] is not (name=="muted")):
            raise Incomplete("soft mute window left its verified live phase/state")
        self.data["windows"].append({"name":name,"phase_index":phase_index,"window_ns":[end-WINDOW_NS,end],
            "gate":deepcopy(gate),"event_end_count":len(self.runner.replay.events)})
        self.runner.camera.mark("jbv1_esp_"+name);self.save()
    def on(self):
        before=self.capture(False,"before_popup_mute")
        if self.current()["muted"] is not False:
            raise Incomplete("popup mute starts from an unowned mute state")
        fields=before["fields"]
        if not isinstance(fields.get("app_info"),str) or fields.get("device_generation") != "GN2":
            raise Incomplete("popup mute lacks actual app-info/GN2 context")
        context=(_selector("tvJBV1info",text=fields["app_info"]),_selector("tvV1C",text="GN2"),
                 _selector("tvPriorityFrequency",text="34.700"),_selector("tvPriorityBand",text="Ka band"))
        intent={"muted":True,"pending_ns":time.monotonic_ns(),"event_start_count":len(self.runner.replay.events),
                "before_ui":deepcopy(before),"status":"intent_recorded"}
        self.data["intents"].append(intent);self.save();count=len(self.driver.actions)
        try:
            action=self.driver.validated_window_touch("esp_mute_on",_selector("rl",class_name="android.widget.RelativeLayout"),context=context,value=True)
            intent.update(action=deepcopy(action),before_ui=deepcopy(self.driver.observations[-1]));self.save()
            deadline=action["host_bounds_ns"][1]+45_000_000_000
            result=_wait_app(self.runner,self.driver,None,start_ns=action["host_bounds_ns"][1],deadline_ns=deadline,label="popup_mute_readback",
                judge=lambda **window:grade_soft_mute_round_trip(intent["before_ui"],action,self.runner.replay.events,
                    self.driver.observations,original_model=self.original,**window))
            _pump(self.runner);closed=time.monotonic_ns()
            if result["result"]=="PASS":
                result=grade_soft_mute_round_trip(intent["before_ui"],action,self.runner.replay.events,self.driver.observations,
                    original_model=self.original,deadline_ns=closed,observed_until_ns=closed)
            intent.update(result=result,closed_ns=closed,event_end_count=len(self.runner.replay.events),status="verified" if result["result"]=="PASS" else "not_verified")
            self.save();_require_pass(result);return result
        except BaseException as exc:
            if len(self.driver.actions)>count:intent.setdefault("action",deepcopy(self.driver.actions[count]))
            intent.update(error=type(exc).__name__,status="input_or_readback_failed");self.save();raise
    def check(self,result):
        self.data["result"]=result;self.save()
        self.proof["checks"][:]=[row for row in self.proof["checks"] if row.get("check")!=CHECK]
        self.proof["checks"].append(result)
    def restored_capture(self,barrier):
        fresh = time.monotonic_ns()
        def judge(*,deadline_ns,observed_until_ns=None):
            self.current()
            feedback=[row for row in display_feedback(self.runner.replay.events,after_ns=barrier,before_ns=deadline_ns)
                      if row["muted"] is False and (row["main_volume"],row["mute_volume"])==(self.original["mainVolume"],self.original["mutedVolume"])]
            if not feedback:return {"result":"INCOMPLETE","reason":"no fresh returned false state for cleanup"}
            app=grade_state(_known(self.driver.observations),{"screen":"v1","connected":True,"user_muted":False},
                session_id=self.driver.session_id,boot_id=self.driver.boot_id,package=PACKAGE,
                start_ns=max(fresh,barrier,feedback[0]["event"]["hostMonotonicNs"]),deadline_ns=deadline_ns,observed_until_ns=observed_until_ns)
            return {**app,"returned_feedback":feedback[0]}
        result=_wait_app(self.runner,self.driver,None,start_ns=barrier,label="soft_mute_restored",judge=judge)
        _require_pass(result);return result
    def state_feedback(self):
        def judge(*,deadline_ns,observed_until_ns=None):
            self.current()
            commands=[row for row in self.runner.replay.events[self.data["anchor_index"]+1:]
                      if row.get("state")=="detector_command" and row.get("commandID") in (0x34,0x35)
                      and _command_valid(row,row["commandID"],b"")]
            barrier=commands[-1]["hostMonotonicNs"] if commands else self.data["original_callback"]["hostMonotonicNs"]
            feedback=display_feedback(self.runner.replay.events,after_ns=barrier,before_ns=deadline_ns)
            return {"result":"PASS","feedback":feedback[-1]} if feedback else {
                "result":"INCOMPLETE","reason":"cleanup has no returned feedback after the last actual mute command"}
        result=_wait_app(self.runner,self.driver,None,start_ns=time.monotonic_ns(),label="soft_cleanup_wire_state",judge=judge)
        _require_pass(result);return result["feedback"]
    def restore(self):
        try:
            feedback=self.state_feedback();barrier=feedback["event"]["hostMonotonicNs"]
            if feedback["muted"]:
                on=next((row for row in self.data["intents"] if row.get("muted") is True),{})
                if _owned_on_event(self.runner.replay.events,on,self.original,self.data["binding"]["generation"]) is None:
                    raise Incomplete("fixture recovery refuses an unowned mute")
                if "fixture_recovery" in self.data:
                    raise Incomplete("fixture recovery does not retry an earlier reset attempt")
                self.data.setdefault("result",{"check":CHECK,"result":"INCOMPLETE","reason":"policy unmute did not complete before recovery","scope":SCOPE})
                self.check(self.data["result"])
                recovery={"status":"intent_recorded","pending_ns":time.monotonic_ns(),"scope":"recovery_only_not_app_command"}
                self.data["fixture_recovery"]=recovery;self.save()
                try:
                    receipt=self.runner.replay.reset_fixture_soft_mute()
                    recovery.update(receipt=deepcopy(receipt),status="command_written")
                except BaseException as exc:
                    recovery.update(status="uncertain",error=type(exc).__name__,receipt=deepcopy(getattr(exc,"fixture_recovery_receipt",None)))
                    self.save();raise
                self.save()
                if (receipt.get("scope")!="recovery_only_not_app_command" or receipt.get("app_command_emitted") is not False
                        or receipt.get("write_attempts")!=1 or receipt.get("bytes_written")!=1
                        or receipt.get("transport_outcome")!="command_written"
                        or not _bounds([receipt.get("request_before_ns"),receipt.get("request_after_ns")])):
                    raise Incomplete("fixture recovery has no once-only written reset receipt")
                barrier=receipt["request_before_ns"]
            else:
                offs=[row for row in self.runner.replay.events if row.get("state")=="detector_command" and row.get("commandID")==0x35
                      and _command_valid(row,0x35,b"")]
                if offs:barrier=offs[-1]["hostMonotonicNs"]
            result=self.restored_capture(barrier)
            self.data.update(restoration="verified",restoration_event_count=len(self.runner.replay.events),restored_evidence=result)
            self.save()
        except BaseException as exc:
            self.data.update(restoration="unverified",restoration_error=type(exc).__name__);self.save();raise


def start_soft_mute(runner,driver,proof,original_model):
    """Return only after durable policy intent exists, before core phase 2 input."""
    owner=_SoftMute(runner,driver,proof,original_model)
    try:
        before=owner.capture(False,"original_soft_mute_false");owner.data["original_ui"]=deepcopy(before);owner.save()
        owner.hold("before",before,1);on=owner.on();owner.hold("muted",on["app_readback"]["witness"],1)
        before=owner.capture(True,"before_policy_stimulus");now=time.monotonic_ns()
        owner.data["intents"].append({"muted":False,"input_method":"authored_policy_stimulus","status":"intent_recorded",
            "pending_ns":now,"response_deadline_ns":now+45_000_000_000,"before_ui":deepcopy(before),
            "generation":owner.data["binding"]["generation"],"scenario_sha256":owner.data["scenario_sha256"],
            "event_start_count":len(runner.replay.events)})
        owner.save();return deepcopy(owner.data["intents"][-1])
    except BaseException as exc:
        owner.data["collection_error"]=type(exc).__name__
        owner.check({"check":CHECK,"result":"FAIL" if isinstance(exc,BehaviorFailure) else "INCOMPLETE","reason":str(exc),"scope":SCOPE})
        raise


def finish_soft_mute_policy(runner,driver,proof,original_model,*,clear_phase,new_phase):
    owner=_SoftMute(runner,driver,proof,original_model,resume=True)
    try:
        if len(owner.data["intents"])!=2 or owner.data["intents"][1].get("status")!="intent_recorded":
            raise Incomplete("soft policy intent was not recorded before its source controls")
        intent=owner.data["intents"][1]
        intent.update(clear_phase=deepcopy(clear_phase),new_phase=deepcopy(new_phase));owner.save()
        deadline=intent["response_deadline_ns"]
        def grade(**window):
            owner.current()
            return grade_policy_unmute(runner.replay.events,driver.observations,intent,owner.data["intents"][0],owner.original,
                controls=runner.replay.control_requests,clear_phase=clear_phase,new_phase=new_phase,scenario_path=owner.scenario_path,**window)
        result=_wait_app(runner,driver,None,start_ns=intent["pending_ns"],deadline_ns=deadline,label="policy_new_ka_readback",judge=grade)
        _pump(runner);closed=min(time.monotonic_ns(),deadline)
        if result["result"]=="PASS":result=grade(deadline_ns=closed,observed_until_ns=closed)
        intent.update(result=result,action=result.get("action"),closed_ns=closed,event_end_count=len(runner.replay.events),status="verified" if result["result"]=="PASS" else "not_verified")
        owner.save();_require_pass(result)
        owner.hold("after",result["app_readback"]["witness"],3)
        owner.restore();owner.data["collection_completed"]=True;owner.save()
        owner.check({"check":CHECK,"result":"PASS","scope":SCOPE,"transactions":[row["result"] for row in owner.data["intents"]],"evidence":"jbv1/soft-mute.json"})
        return result
    except BaseException as exc:
        owner.data["collection_error"]=type(exc).__name__
        owner.check({"check":CHECK,"result":"FAIL" if isinstance(exc,BehaviorFailure) else "INCOMPLETE","reason":str(exc),"scope":SCOPE})
        raise


def restore_soft_mute(runner,driver,proof,original_model):
    if not (Path(runner.directory)/RECOVERY_FILE).exists():return "not_needed"
    owner=_SoftMute(runner,driver,proof,original_model,resume=True)
    if owner.data.get("restoration")=="verified":return "verified"
    if not owner.data.get("intents"):return "not_needed"
    owner.restore();return owner.data["restoration"]


def _raw_sources(directory, data):
    original = data.get("original_ui", {})
    if not _bounds(original.get("host_bounds_ns")):
        raise Incomplete("ESP mute lacks its original app capture boundary")
    binding = data.get("binding", {})
    if _admit(data.get("observations", []), session_id=binding.get("session_id"),
              boot_id=binding.get("boot_id"), package=PACKAGE):
        raise Incomplete("ESP mute observations changed their admitted source/session order")
    observations = [row for row in data.get("observations", []) if _bounds(row.get("host_bounds_ns"))
                    and row["host_bounds_ns"][0] >= original["host_bounds_ns"][0]]
    for row in observations:
        name = row.get("ui_xml_path")
        if not isinstance(name, str) or Path(name).name != name:
            raise Incomplete("ESP mute app observation lacks its retained original XML")
        path = directory/"jbv1"/"android"/name
        raw = path.read_bytes()
        if path.is_symlink() or hashlib.sha256(raw).hexdigest() != row.get("ui_xml_sha256"):
            raise Incomplete("ESP mute original UI source changed")
        nodes = parse_ui(raw)
        fields = {**_read_v1_nodes(nodes), **read_soft_mute_fields(SimpleNamespace(nodes=nodes))}
        keys = (*USER_FIELDS, "screen", "connected", "has_alert", "band", "frequency", "app_info", "device_generation")
        if any(not _same(row.get("fields", {}).get(key), fields.get(key)) for key in keys):
            raise Incomplete("ESP mute app projection differs from its original memo or live-app context")
    return observations


def analyze_soft_mute(directory,*,frames_factory=None):
    """Rejoin real source controls and every original physical exposure."""
    from behavior_capture import RecordedFrames
    from behavior_visual import _visible
    from jbv1 import observe_jbv1_primary
    directory=Path(directory)
    proof=json.loads((directory/"jbv1"/"round-trip.json").read_text())
    plan=json.loads((directory/"observations.json").read_text())
    data=json.loads((directory/"jbv1"/"soft-mute.json").read_text())
    path=directory/"jbv1"/"replay"/"behavior_replay_result.json";replay=json.loads(path.read_text())
    if (proof.get("collection_completed") is not True or plan.get("capture_completed") is not True
            or data.get("collection_completed") is not True or data.get("restoration")!="verified" or "fixture_recovery" in data
            or not isinstance(replay.get("fixture_recovery_requests"),list) or replay["fixture_recovery_requests"]
            or not _same(proof.get("soft_mute"),data) or proof.get("identity")!=plan.get("identity")
            or data.get("binding",{}).get("identity")!=proof.get("identity") or replay.get("lifecycle_completed") is not True
            or hashlib.sha256(path.read_bytes()).hexdigest()!=proof.get("replay_sha256")):
        raise Incomplete("soft policy analysis requires completed source-bound collection without fixture recovery")
    events=replay["events"];anchor,end=data.get("anchor_index"),data.get("restoration_event_count")
    if (type(anchor) is not int or type(end) is not int or not 0<=anchor<end<=len(events)
            or not _same(events[anchor],data.get("original_callback"))
            or any((row.get("state")=="detector_command" and (not _same(row.get("modelState"),data["original_model"])
                or row.get("transportGeneration")!=data["binding"]["generation"] or row.get("commandID")==0x39))
                or (row.get("state")=="session_transport" and row.get("active") is False)
                or row.get("state") in ("notification_dropped","notification_skipped") for row in events[anchor+1:end])):
        raise Incomplete("soft policy source ownership or complete delivery changed")
    observations=_raw_sources(directory,data);intents=data.get("intents",[]);windows=data.get("windows",[])
    if len(intents)!=2 or [row.get("muted") for row in intents]!=[True,False] or [w.get("name") for w in windows]!=["before","muted","after"]:
        raise Incomplete("soft policy lacks its one popup ON, policy intent and ordered windows")
    results=[]
    for index,intent in enumerate(intents):
        count,closed=intent.get("event_end_count"),intent.get("closed_ns")
        if (intent.get("before_ui") not in observations or type(count) is not int or not 0<count<=len(events)
                or type(closed) is not int or any(type(row.get("hostMonotonicNs")) is int and row["hostMonotonicNs"]<=closed for row in events[count:])):
            raise Incomplete("soft policy closed event boundary omitted an earlier callback")
        if index==0:
            if intent["action"] not in proof.get("android_actions",[]):raise Incomplete("popup input lacks original Android action")
            result=grade_soft_mute_round_trip(intent["before_ui"],intent["action"],events[:count],observations,
                original_model=data["original_model"],deadline_ns=closed,observed_until_ns=closed)
        else:
            result=grade_policy_unmute(events[:count],observations,intent,intents[0],data["original_model"],
                controls=replay.get("control_requests",[]),clear_phase=intent["clear_phase"],new_phase=intent["new_phase"],
                scenario_path=directory/"jbv1"/"replay"/"replay_scenario.json",deadline_ns=closed,observed_until_ns=closed)
            if not _same(result.get("action"),intent.get("action")):raise Incomplete("policy action differs from actual source controls")
        _require_pass(result);results.append(result)
    phases={i:accepted_phase(events,i) for i in (1,3,4)}
    if any(value is None for value in phases.values()):raise Incomplete("soft policy physical phase bounds are incomplete")
    limits=[intents[0]["action"]["host_bounds_ns"][0],intents[1]["clear_phase"]["control"]["request_before_ns"],phases[4]["request"]["requestedHostMonotonicNs"]]
    gates=[data["original_ui"],results[0]["app_readback"]["witness"],results[1]["app_readback"]["witness"]]
    previous=0
    for index,(window,gate) in enumerate(zip(windows,gates)):
        phase_index=3 if index==2 else 1;bounds=window.get("window_ns")
        if (window.get("phase_index")!=phase_index or not _bounds(bounds) or bounds[1]-bounds[0]!=WINDOW_NS
                or bounds[0]<max(previous,gate["host_bounds_ns"][1],phases[phase_index]["accepted_ns"])
                or gate not in observations or window.get("gate")!=gate or bounds[1]>limits[index]):
            raise Incomplete("soft policy camera window crossed its independently confirmed state/source")
        previous=bounds[1]
    frames=(frames_factory or RecordedFrames)(directory/"camera");states=[]
    for window in windows:
        rows=frames.native_observations(*window["window_ns"],observe_jbv1_primary)
        expected={**phases[window["phase_index"]]["expected"],"physical_muted":window["name"]=="muted"}
        wrong=[row for row in rows if _visible(row) and all(row.get(key) is not None for key in expected) and any(row[key]!=value for key,value in expected.items())]
        unknown=[row for row in rows if not _visible(row) or any(row.get(key) is None for key in expected)]
        wrong_link=[row for row in rows if row.get("ble_badge",{}).get("state")=="readable" and row["ble_badge"].get("color")!="green"]
        unknown_link=[row for row in rows if row.get("ble_badge",{}).get("state")!="readable"]
        status="FAIL" if wrong or wrong_link else "INCOMPLETE" if unknown or unknown_link or not rows else "PASS"
        name="esp-"+window["name"]+"-pixels.json";atomic_json(directory/"jbv1"/name,{"window":window,"observations":rows})
        states.append({"name":window["name"],"result":status,"window_ns":window["window_ns"],"expected":expected,"native_frames":len(rows),"pixels_path":name})
    statuses=[row["result"] for row in states]
    result={"check":VISUAL_CHECK,"result":"FAIL" if "FAIL" in statuses else "PASS" if statuses==["PASS"]*3 else "INCOMPLETE",
            "scope":SCOPE,"states":states,"manual_undo_qualified":False}
    atomic_json(directory/"jbv1"/"soft-mute-visual-result.json",result);return result
