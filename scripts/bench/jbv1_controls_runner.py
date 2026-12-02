"""Preserving real-app detector volume controls inside the admitted JBV1 run.

The caller owns the live replay, DUT/camera lease and final app restoration.
Every slider input is issued once. Independent callbacks and UI reads resolve
its outcome; compensation targets the original values rather than retrying it.
"""
from __future__ import annotations

from copy import deepcopy
import json
from pathlib import Path
import time

from android import AndroidObservationDeadline, Selector, parse_ui
from behavior_state import BehaviorFailure, Incomplete, atomic_json
from jbv1 import PACKAGE, _pump, _same, _wait_transaction, display_feedback
from jbv1_controls import (CHANNEL_KEYS, VOLUME_KEYS, _command_valid,
                           current_volume_cases, grade_volume_round_trip)

RECOVERY_FILE = "jbv1-controls-recovery.json"
RANGE_CHECK = "jbv1_detector_volume_range"
RESTORATION_CHECK = "jbv1_detector_volume_restoration"
SLIDERS = {"main":"sbAlertV1", "muted":"sbAlertV1Muted"}


def _model(events):
    rows = [row for row in events if row.get("state") == "detector_command"]
    if not rows or not isinstance(rows[-1].get("modelState"),dict):
        raise Incomplete("detector controls lack an actual current model callback")
    row = rows[-1]
    current_volume_cases(row["modelState"])
    return deepcopy(row["modelState"]), row


def _require(result):
    if result.get("result") != "PASS":
        error = BehaviorFailure if result.get("result") == "FAIL" else Incomplete
        raise error(result.get("reason","JBV1 detector volume control is incomplete"))


class _Volumes:
    def __init__(self, runner, driver, proof, recovery_path, original_model):
        self.runner,self.driver,self.proof = runner,driver,proof
        self.original = deepcopy(original_model)
        current_volume_cases(self.original)
        if (self.original["mainVolume"] != self.original["savedMainVolume"]
                or self.original["mutedVolume"] != self.original["savedMutedVolume"]):
            raise Incomplete("this preserving app route requires equal original current and saved pairs")
        self.path = Path(recovery_path).with_name(RECOVERY_FILE)
        self.proof_path = self.path.parent/"jbv1"/"controls.json"
        if self.path.exists() or self.proof_path.exists():
            raise Incomplete("detector control ownership already exists")
        _pump(runner)
        model,source = _model(runner.replay.events)
        if not _same(model,self.original) or type(source.get("transportGeneration")) is not int:
            raise Incomplete("detector control baseline differs from the admitted original model")
        self.generation = source["transportGeneration"]
        self.anchor_index = max(index for index,row in enumerate(runner.replay.events) if row is source)
        feedback = display_feedback(runner.replay.events,after_ns=1,before_ns=time.monotonic_ns())
        if not feedback or (feedback[-1]["main_volume"],feedback[-1]["mute_volume"]) != (
                self.original["mainVolume"],self.original["mutedVolume"]):
            raise Incomplete("detector controls require an independently returned original current pair")
        self.data = {"schema":1,"binding":{"identity":deepcopy(proof.get("identity")),
            "session_id":driver.session_id,"boot_id":driver.boot_id,"transport_generation":self.generation},
            "original_model":deepcopy(self.original),"original_callback":deepcopy(source),
            "anchor_index":self.anchor_index,
            "original_feedback":deepcopy(feedback[-1]),"intents":[],"collection_completed":False,
            "restoration":"required","saved_preservation_scope":"unchanged detector model only; no all-volume query invented",
            "soft_mute":{"status":"not_attempted","reason":"no verified app soft-mute control route supplied"}}
        self.save()

    def save(self):
        atomic_json(self.path,self.data)
        atomic_json(self.proof_path,self.data)
        self.proof["controls"] = {"proof_file":"jbv1/controls.json","recovery_file":self.path.name,
            "collection_completed":self.data["collection_completed"],"restoration":self.data["restoration"]}

    def current(self):
        _pump(self.runner)
        model,source = _model(self.runner.replay.events)
        if source.get("transportGeneration") != self.generation:
            raise Incomplete("detector control transport generation changed")
        sequence = self.data["original_callback"]["commandSequence"]
        when = self.data["original_callback"]["hostMonotonicNs"]
        unrelated = {key:value for key,value in self.original.items() if key not in VOLUME_KEYS}
        for row in self.runner.replay.events[self.anchor_index+1:]:
            if row.get("state") == "session_transport" and row.get("active") is False:
                if row.get("transportGeneration") in (None,self.generation):
                    raise Incomplete("detector control transport retired before cleanup")
            if row.get("state") == "detector_command":
                model = row.get("modelState")
                if (row.get("transportGeneration") != self.generation
                        or type(row.get("commandSequence")) is not int or row["commandSequence"] <= sequence
                        or type(row.get("hostMonotonicNs")) is not int or row["hostMonotonicNs"] < when):
                    raise Incomplete("detector control callback sequence or generation changed")
                if (not isinstance(model,dict)
                        or not _same({key:value for key,value in model.items() if key not in VOLUME_KEYS},unrelated)):
                    raise Incomplete("detector control cleanup refuses a transient unowned model change")
                sequence,when = row["commandSequence"],row["hostMonotonicNs"]
        return model

    def capture(self, expected, label, *, deadline_ns=None, allow_app_mute=False):
        deadline = min(time.monotonic_ns()+45_000_000_000,deadline_ns) if deadline_ns is not None else time.monotonic_ns()+45_000_000_000
        while time.monotonic_ns() < deadline:
            try:
                observed = self.driver.observe(label,deadline_ns=deadline)
            except AndroidObservationDeadline:
                break
            _pump(self.runner)
            fields = observed.get("fields",{})
            if (fields.get("screen") != "volume" or type(fields.get("app_muted")) is not bool
                    or (not allow_app_mute and fields["app_muted"] is not False)
                    or fields.get("main_volume") != expected["mainVolume"]
                    or fields.get("mute_volume") != expected["mutedVolume"]):
                continue
            raw = (self.driver.directory/observed["ui_xml_path"]).read_text()
            nodes = parse_ui(raw)
            controls = {}
            for channel,resource in SLIDERS.items():
                matching = [node for node in nodes if node.package == PACKAGE
                            and node.resource_id == PACKAGE+":id/"+resource]
                if len(matching) != 1:
                    raise Incomplete("detector volume slider is missing or ambiguous")
                node = matching[0]
                info = node.range_info
                if (not node.visible or not node.enabled or node.class_name != "android.widget.SeekBar"
                        or 16908349 not in node.action_ids or info is None
                        or dict(info) != {"type":0,"min":0.0,"max":9.0,"current":float(expected[CHANNEL_KEYS[channel]])}
                        or node.bounds[0] < 0 or node.bounds[1] < 0
                        or node.bounds[2] <= node.bounds[0] or node.bounds[3] <= node.bounds[1]
                        or node.attributes.get("password") == "true"):
                    raise Incomplete("detector volume slider has unsupported or stale native capabilities")
                controls[channel] = {"resource_id":node.resource_id,"bounds":list(node.bounds),
                                     "range":dict(info),"actions":list(node.action_ids)}
            if not _same(self.current(),expected):
                raise Incomplete("detector model changed before the selected slider input")
            return observed,controls
        raise Incomplete("actual volume dialog did not freshly agree with the detector model")

    def actual_effects(self, intent):
        action = intent.get("action")
        if not action or not isinstance(action.get("host_bounds_ns"),(list,tuple)):
            return
        start = action["host_bounds_ns"][0]
        if type(start) is not int:
            return
        following = [row["host_bounds_ns"][0] for row in self.driver.actions
                     if isinstance(row.get("host_bounds_ns"),(list,tuple)) and len(row["host_bounds_ns"]) == 2
                     and type(row["host_bounds_ns"][0]) is int and row["host_bounds_ns"][0] > start]
        end = min(following)-1 if following else time.monotonic_ns()
        candidates = []
        for event in self.runner.replay.events:
            if (event.get("state") != "detector_command" or event.get("commandID") != 0x39
                    or type(event.get("hostMonotonicNs")) is not int or not start <= event["hostMonotonicNs"] <= end
                    or event.get("transportGeneration") != self.generation):
                continue
            try:
                payload = bytes.fromhex(event.get("payloadHex",""))
            except (TypeError,ValueError):
                continue
            if len(payload) != 3 or any(value > 9 for value in payload[:2]) or not _command_valid(event,0x39,payload):
                continue
            actual = deepcopy(intent["before_model"])
            actual.update(mainVolume=payload[0],mutedVolume=payload[1])
            if payload[2] & 4:
                actual.update(savedMainVolume=payload[0],savedMutedVolume=payload[1])
            if _same(event.get("modelState"),actual):
                candidates.append({"event":deepcopy(event),"model":actual,"save":bool(payload[2]&4)})
        intent["actual_effects"] = candidates
        self.save()

    def change(self, channel, value, *, restoring=False, save=False):
        before_model = self.current()
        before,controls = self.capture(before_model,"before_detector_volume",allow_app_mute=restoring)
        expected = deepcopy(before_model)
        expected[CHANNEL_KEYS[channel]] = value
        if save:
            expected.update(savedMainVolume=expected["mainVolume"],savedMutedVolume=expected["mutedVolume"])
        if expected == before_model:
            raise Incomplete("detector volume input selected no changed value")
        intent = {"id":len(self.data["intents"])+1,"channel":channel,"value":value,"save":save,
            "kind":"restore" if restoring else "change","before_model":before_model,"expected_model":expected,
            "before_ui":deepcopy(before),"native_controls":controls,"status":"intent_recorded"}
        self.data["intents"].append(intent)
        self.data["restoration"] = "required"
        self.save()
        count = len(self.driver.actions)
        try:
            action = self.driver.semantic_set_progress("restore_detector_volume" if restoring else "detector_volume",
                Selector(package=PACKAGE,resource_id=PACKAGE+":id/"+SLIDERS[channel],visible=True),value)
            intent["action"] = deepcopy(action)
            # The adapter's independently retained fresh pre-input capture is
            # the causal baseline, rather than a projected requested value.
            baseline = self.driver.observations[-1]
            self.save()
            receipt = action.get("control_receipt",{})
            if (action.get("input_method") != "semantic_set_progress"
                    or receipt.get("control_action") != "set_progress"
                    or receipt.get("target_package") != PACKAGE
                    or receipt.get("target_resource_id") != PACKAGE+":id/"+SLIDERS[channel]
                    or receipt.get("requested_value") != value
                    or any(receipt.get(key) is not True for key in ("response_admitted","action_attempted","accepted"))):
                raise Incomplete("detector volume intent lacks its exact accepted native slider receipt")
            result = _wait_transaction(self.runner,self.driver,action,
                lambda **window:grade_volume_round_trip(baseline,action,self.runner.replay.events,
                    self.driver.observations,channel=channel,value=value,before_model=before_model,save=save,
                    require_volume_query=False,require_saved_readback=False,app_muted=False if restoring else None,**window),
                label="restored_detector_volume" if restoring else "detector_volume_readback")
            # Close this case before the next input. Later deliberate volume
            # changes must not enter its offline response window.
            closed = time.monotonic_ns()
            if result.get("result") == "PASS":
                result = grade_volume_round_trip(baseline,action,self.runner.replay.events,
                    self.driver.observations,channel=channel,value=value,before_model=before_model,save=save,
                    require_volume_query=False,require_saved_readback=False,app_muted=False if restoring else None,
                    deadline_ns=closed,observed_until_ns=closed)
            intent.update(result=result,closed_ns=closed,response_deadline_ns=action["host_bounds_ns"][1]+45_000_000_000,
                          status="verified" if result.get("result") == "PASS" else "not_verified")
            self.save()
            _require(result)
            return result
        except BaseException as exc:
            if len(self.driver.actions) > count:
                intent.setdefault("action",deepcopy(self.driver.actions[count]))
            intent.update(error=type(exc).__name__,status="input_or_readback_failed")
            self.save()
            raise
        finally:
            _pump(self.runner)
            self.actual_effects(intent)

    def restore(self):
        try:
            current = self.current()
            last = self.data["intents"][-1] if self.data["intents"] else None
            if last:
                self.actual_effects(last)
                owned = [last["before_model"],last["expected_model"],
                         *(effect["model"] for effect in last.get("actual_effects",()))]
            else:
                owned = [self.original]
            if not any(_same(current,model) for model in owned):
                raise Incomplete("detector volume cleanup refuses an unowned model change")
            # A known actual SAVE write can be compensated by the same app
            # route because admission required identical original saved/current pairs.
            saves = {row["channel"]:row.get("actual_effects",[])[-1]["save"]
                     for row in self.data["intents"] if row.get("actual_effects")}
            errors = []
            for channel,key in CHANNEL_KEYS.items():
                current = self.current()
                if current[key] != self.original[key]:
                    try:
                        self.change(channel,self.original[key],restoring=True,save=saves.get(channel,False))
                    except BaseException as exc:
                        errors.append(type(exc).__name__)
            barrier = max([self.data["original_feedback"]["event"]["hostMonotonicNs"],
                *(intent.get("action",{}).get("host_bounds_ns",[0,0])[1] for intent in self.data["intents"])])
            deadline = time.monotonic_ns()+45_000_000_000
            while time.monotonic_ns() < deadline:
                observed,_ = self.capture(self.original,"detector_volumes_restored",deadline_ns=deadline)
                current = self.current()
                feedback = display_feedback(self.runner.replay.events,after_ns=barrier,before_ns=time.monotonic_ns())
                if (_same(current,self.original) and feedback
                        and feedback[-1]["main_volume"] == self.original["mainVolume"]
                        and feedback[-1]["mute_volume"] == self.original["mutedVolume"]
                        and feedback[-1]["muted"] is self.data["original_feedback"]["muted"]):
                    self.data.update(restoration="verified",restored_evidence={"model":current,
                        "ui":observed,"feedback":deepcopy(feedback[-1]),"cleanup_input_errors":errors})
                    self.save()
                    return {"check":RESTORATION_CHECK,"result":"PASS","evidence":"jbv1/controls.json",
                            "scope":"all four original detector volumes, unrelated model fields and fresh current-pair feedback/UI"}
            raise Incomplete("all original detector volumes lack fresh cleanup proof")
        except BaseException as exc:
            self.data.update(restoration="unverified",restoration_error=type(exc).__name__)
            self.save()
            raise


def run_controls(runner, driver, proof, recovery_path, original_model):
    """Append real detector/app volume checks; leave the original dialog open."""
    owner = _Volumes(runner,driver,proof,recovery_path,original_model)
    failure = None
    try:
        results = []
        for case in current_volume_cases(original_model):
            if not _same(owner.current(),case["before_model"]):
                raise Incomplete("detector volume sequence no longer matches its prior confirmed value")
            results.append(owner.change(case["channel"],case["value"]))
        owner.data["collection_completed"] = True
        owner.save()
        proof["checks"].append({"check":RANGE_CHECK,"result":"PASS","evidence":"jbv1/controls.json",
            "cases":results,"scope":"both detector current volumes 0..9; saved preservation model-only"})
        from jbv1_app_volume import run_app_volume
        proof["checks"].append(run_app_volume(runner,driver,deepcopy(original_model)))
    except BaseException as exc:
        failure = exc
        owner.data["collection_error"] = type(exc).__name__
        owner.save()
        if not any(row.get("check") == RANGE_CHECK for row in proof["checks"]):
            proof["checks"].append({"check":RANGE_CHECK,"result":"FAIL" if isinstance(exc,BehaviorFailure) else "INCOMPLETE",
                "reason":str(exc),"evidence":"jbv1/controls.json"})
        raise
    finally:
        try:
            proof["checks"].append(owner.restore())
        except BaseException as exc:
            proof["checks"].append({"check":RESTORATION_CHECK,
                "result":"FAIL" if isinstance(exc,BehaviorFailure) else "INCOMPLETE",
                "reason":str(exc),"evidence":"jbv1/controls.json"})
            if failure is None:
                raise
