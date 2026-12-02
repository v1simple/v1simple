"""All app/system volume levels, independently of detector volume and mute."""
from copy import deepcopy
import hashlib
import json
import os
from pathlib import Path
import time
from types import SimpleNamespace

from android import AndroidError, AndroidObservationDeadline, parse_ui
from behavior_state import BehaviorFailure, Incomplete, atomic_json
from jbv1 import PACKAGE, _identity, _pump, _selector, display_feedback, read_v1_fields


RECOVERY_FILE = "jbv1-app-volume-recovery.json"
CHECK = "jbv1_app_volume_range"


def _model_equal(left,right):
    try:
        return json.dumps(left,sort_keys=True,allow_nan=False) == json.dumps(right,sort_keys=True,allow_nan=False)
    except (TypeError,ValueError):
        return False


class _DialogUnavailable(Incomplete):
    pass


def read_app_volume(snapshot):
    """Decode original range metadata and the independent detector pair."""
    nodes = parse_ui(snapshot.raw_xml)
    fields = read_v1_fields(SimpleNamespace(**{**vars(snapshot),"nodes":nodes}))
    if fields.get("screen") != "volume":
        raise _DialogUnavailable("JBV1 app-volume dialog is not yet observable")
    result = {key:fields[key] for key in ("main_volume","mute_volume","app_muted")}
    for resource,key,maximum in (("sbAlert","app_volume",15),("sbAlertV1","main_volume",9),
                                 ("sbAlertV1Muted","mute_volume",9)):
        matches = [node for node in nodes if _selector(resource).matches(node)]
        if len(matches) != 1 or not matches[0].enabled or matches[0].class_name != "android.widget.SeekBar":
            raise Incomplete("JBV1 volume slider is missing, disabled or ambiguous")
        try:
            current = matches[0].range_info
        except AndroidError as exc:
            raise Incomplete("JBV1 volume range metadata is malformed") from exc
        if (current is None or current["type"] != 0 or current["min"] != 0 or current["max"] != maximum
                or current["current"] != int(current["current"]) or 16908349 not in matches[0].action_ids):
            raise Incomplete("JBV1 volume slider lacks its supported complete integer range and action")
        value = int(current["current"])
        if key != "app_volume" and value != result[key]:
            raise Incomplete("JBV1 detector volume label and slider disagree")
        result[key] = value
    return result


def all_levels(original):
    if type(original) is not int or not 0 <= original <= 15:
        raise ValueError("app volume needs its observed original integer level")
    return [(original+offset)%16 for offset in range(1,17)]


def grade_independence(events,action,before_model,*,start_event_index,end_event_index,generation,muted,deadline_ns):
    """Require real current-pair packets and unchanged complete model callbacks."""
    result = {"check":CHECK,"result":"INCOMPLETE"}
    if (type(start_event_index) is not int or type(end_event_index) is not int
            or not 0 <= start_event_index <= end_event_index <= len(events)
            or type(generation) is not int or generation < 0 or type(muted) is not bool):
        return {**result,"reason":"app-volume observation lacks a valid source boundary and session baseline"}
    start = action["host_bounds_ns"][1]
    span = events[start_event_index:end_event_index]
    # An owner transition without a native timestamp is bounded by original
    # event order, never by its possibly delayed log-observer timestamp.
    if any(event.get("state") == "session_transport" and event.get("active") is False
           and (type(event.get("hostMonotonicNs")) is not int or event["hostMonotonicNs"] <= deadline_ns) for event in span):
        return {**result,"reason":"upstream transport retired during the app-volume observation"}
    commands = [event for event in span if event.get("state") == "detector_command"]
    if any(type(event.get("hostMonotonicNs")) is not int for event in commands):
        return {**result,"reason":"app-volume model callback lacks its actual native time"}
    commands = [event for event in commands if event["hostMonotonicNs"] <= deadline_ns]
    if any(event.get("commandID") in (0x39,0x34,0x35) for event in commands):
        return {**result,"result":"FAIL","reason":"app/system volume emitted a detector volume or mute command"}
    for event in commands:
        if (type(event.get("transportGeneration")) is not int or event["transportGeneration"] != generation
                or type(event.get("commandSequence")) is not int or event["commandSequence"] <= 0):
            return {**result,"reason":"app-volume callback lacks its unchanged upstream session"}
        if not _model_equal(event.get("modelState"),before_model):
            return {**result,"result":"FAIL","reason":"app/system volume changed the complete detector model"}
    fresh = [event for event in commands if type(event.get("hostMonotonicNs")) is int
             and start <= event["hostMonotonicNs"] <= deadline_ns and event.get("accepted") is True]
    feedback = display_feedback(span,after_ns=start,before_ns=deadline_ns)
    if any(row["main_volume"] != before_model["mainVolume"] or row["mute_volume"] != before_model["mutedVolume"]
           or row["muted"] is not muted for row in feedback):
        return {**result,"result":"FAIL","reason":"app/system volume altered actual current-pair or detector-mute feedback"}
    if not fresh or not feedback:
        return {**result,"reason":"app-volume lacks fresh unchanged model callback and actual current-pair packet"}
    return {**result,"result":"PASS","callback":fresh[-1],"current_pair":feedback[-1],
            "scope":"app/system slider and fresh upstream acceptance; no physical BLE receipt claim"}


class _Owner:
    def __init__(self,runner,driver,before_model):
        self.runner,self.driver,self.device = runner,driver,driver.device
        self.before_model = deepcopy(before_model)
        self.path = Path(runner.directory)/RECOVERY_FILE
        self.folder = Path(runner.directory)/"jbv1"/"app-volume"
        self.folder.mkdir(mode=0o700,parents=True,exist_ok=False)
        self.value = {"schema":1,"identity":_identity(runner.expected),"captures":[],"intents":[],
                      "before_model":deepcopy(before_model),"restoration":"required","checks":[]}

    def save(self):
        atomic_json(self.path,self.value)

    def close_intent(self,intent):
        intent.setdefault("end_event_index",len(self.runner.replay.events))
        intent.setdefault("closed_ns",time.monotonic_ns())
        self.save()

    def capture(self,label,*,deadline_ns=None,independence=True):
        before = time.monotonic_ns()
        ui = self.device.snapshot(deadline_ns=deadline_ns) if deadline_ns else self.device.snapshot()
        self.driver._record(ui,label)
        fields = read_app_volume(ui)
        if ui.host_start_ns < before:
            raise Incomplete("JBV1 app-volume observation is stale")
        if "binding" not in self.value:
            app,info = self.device.package_info(PACKAGE),self.device.info()
            self.value["binding"] = {"serial":info.serial,"boot_id":ui.boot_id,"version_name":app.version_name,
                "version_code":app.version_code,"backend":ui.observation_backend,"helper":ui.observer_apk_sha256}
            if info.boot_id != ui.boot_id:
                raise Incomplete("Android reboot crossed the original app-volume capture")
        binding = self.value["binding"]
        if (ui.boot_id != binding["boot_id"] or ui.observation_backend != binding["backend"]
                or ui.observer_apk_sha256 != binding["helper"]):
            raise Incomplete("JBV1 app-volume identity changed")
        if label in ("before_app_volume","cleanup_app_volume"):
            app = self.device.package_info(PACKAGE)
            if (app.version_name,app.version_code) != (binding["version_name"],binding["version_code"]):
                raise Incomplete("JBV1 app version changed before an owned app-volume mutation")
        raw = ui.raw_xml.encode()
        path = self.folder/f"ui-{len(self.value['captures'])+1:05d}.xml"
        with path.open("xb") as output:
            output.write(raw)
            output.flush()
            os.fsync(output.fileno())
        path.chmod(0o600)
        descriptor = os.open(self.folder,os.O_RDONLY)
        try:
            os.fsync(descriptor)
        finally:
            os.close(descriptor)
        record = {"label":label,"fields":fields,"host_bounds_ns":[ui.host_start_ns,ui.host_end_ns],
                  "xml_path":str(path.relative_to(self.runner.directory)),"xml_sha256":hashlib.sha256(raw).hexdigest()}
        self.value["captures"].append(record)
        self.save()
        if independence and (fields["app_muted"] is not False or fields["main_volume"] != self.before_model["mainVolume"]
                or fields["mute_volume"] != self.before_model["mutedVolume"]):
            raise BehaviorFailure("app/system volume altered the independent detector current pair or APP MUTED state")
        return record

    def wait_capture(self,label,predicate,deadline,*,independence=True):
        while time.monotonic_ns() < deadline:
            try:
                record = self.capture(label,deadline_ns=deadline,independence=independence)
            except _DialogUnavailable:
                _pump(self.runner)
                continue
            except AndroidObservationDeadline:
                break
            _pump(self.runner)
            if predicate(record):
                return record
        raise Incomplete("JBV1 app-volume readback did not complete within the original input deadline")

    def reopen(self,deadline):
        self.driver.semantic_click("app_volume_close",_selector("ivClose",clickable=True))
        while time.monotonic_ns() < deadline:
            ui = self.device.snapshot(deadline_ns=deadline)
            self.driver._record(ui,"app_volume_closed")
            _pump(self.runner)
            fields = read_v1_fields(ui)
            if fields.get("screen") == "v1" and fields.get("connected") is True:
                break
        else:
            raise Incomplete("JBV1 app-volume dialog did not close after its one input")
        self.driver.semantic_click("app_volume_reopen",_selector("audioButton",clickable=True))

    def cleanup_dialog(self):
        """Resolve a failed close/reopen by observing state, never retrying input."""
        deadline = time.monotonic_ns()+15_000_000_000
        while time.monotonic_ns() < deadline:
            ui = self.device.snapshot(deadline_ns=deadline)
            self.driver._record(ui,"cleanup_app_volume_location")
            fields = read_v1_fields(ui)
            if fields.get("screen") == "volume":
                return self.capture("cleanup_app_volume",independence=False)
            if fields.get("screen") == "v1" and fields.get("connected") is True:
                self.driver.semantic_click("cleanup_open_app_volume",_selector("audioButton",clickable=True))
                return self.wait_capture("cleanup_app_volume",lambda row:True,deadline,independence=False)
            _pump(self.runner)
        raise Incomplete("owned app-volume cleanup cannot observe a safe dialog or connected screen")

    def change(self,target,*,restoring=False):
        before = self.capture("before_app_volume",independence=not restoring)
        current = before["fields"]["app_volume"]
        original = self.value["original"]
        owned = [original]+[row["target"] for row in self.value["intents"]]
        if current not in owned or current == target:
            raise Incomplete("app-volume input does not name a changed original or owned target")
        intent = {"target":target,"before":current,"restoring":restoring,"capture":before["xml_path"],"status":"intent_recorded"}
        intent["start_event_index"] = len(self.runner.replay.events)
        self.value["intents"].append(intent)
        self.save()
        action = self.driver.semantic_set_progress("app_volume",_selector("sbAlert"),target)
        intent["action"] = action
        self.save()
        receipt = action.get("control_receipt") or {}
        if (action.get("input_method") != "semantic_set_progress" or receipt.get("control_action") != "set_progress"
                or any(receipt.get(key) is not True for key in ("accepted","action_attempted","response_admitted"))
                or receipt.get("target_resource_id") != PACKAGE+":id/sbAlert" or receipt.get("target_package") != PACKAGE
                or receipt.get("boot_id") != self.value["binding"]["boot_id"]
                or receipt.get("observer_apk_sha256") != self.value["binding"]["helper"]
                or type(receipt.get("requested_value")) not in (int,float) or receipt["requested_value"] != target):
            raise Incomplete("app-volume change has no admitted actual slider input")
        deadline = action["host_bounds_ns"][1]+15_000_000_000
        intent["response_deadline_ns"] = deadline
        self.wait_capture("app_volume_immediate",lambda row:row["fields"]["app_volume"] == target,deadline,independence=not restoring)
        self.reopen(deadline)
        after = self.wait_capture("app_volume_reopened",lambda row:row["fields"]["app_volume"] == target,deadline,independence=not restoring)
        if restoring:
            intent.update(readback=after,status="owned_original_restored")
            self.close_intent(intent)
            return
        result = {"result":"INCOMPLETE"}
        while time.monotonic_ns() < deadline:
            _pump(self.runner)
            result = grade_independence(self.runner.replay.events,action,self.before_model,
                start_event_index=intent["start_event_index"],end_event_index=len(self.runner.replay.events),
                generation=self.value["generation"],
                muted=self.value["detector_muted"],deadline_ns=time.monotonic_ns())
            if result["result"] != "INCOMPLETE":
                break
            # Read-only polling preserves original input deadline and UI evidence.
            after = self.capture("app_volume_wait",deadline_ns=deadline)
        self.close_intent(intent)
        result = grade_independence(self.runner.replay.events,action,self.before_model,
            start_event_index=intent["start_event_index"],end_event_index=intent["end_event_index"],
            generation=self.value["generation"],muted=self.value["detector_muted"],
            deadline_ns=min(intent["closed_ns"],deadline))
        intent.update(readback=after,evidence=result,status=result["result"])
        self.save()
        if result["result"] != "PASS":
            raise (BehaviorFailure if result["result"] == "FAIL" else Incomplete)(result.get("reason","app-volume incomplete"))
        self.value["checks"].append({"target":target,"readback":after,"independence":result})
        self.save()


def run_app_volume(runner,driver,before_model):
    """Visit all 16 changed levels, reopen each, and restore before fixture stop."""
    path = Path(runner.directory)/RECOVERY_FILE
    if (not isinstance(before_model,dict) or not {"mode","mainVolume","mutedVolume","savedMainVolume",
            "savedMutedVolume","userBytes","sweepDefinitions"} <= before_model.keys()
            or any(type(before_model[key]) is not int or not 0 <= before_model[key] <= 9
                   for key in ("mainVolume","mutedVolume","savedMainVolume","savedMutedVolume"))):
        raise Incomplete("app-volume requires the actual complete detector model baseline")
    if path.exists() or not runner.replay or runner.replay.health_problem():
        raise Incomplete("app-volume requires a new owned journal and the live existing replay")
    callbacks = [event for event in runner.replay.events if event.get("state") == "detector_command"
                 and event.get("accepted") is True and _model_equal(event.get("modelState"),before_model)
                 and type(event.get("transportGeneration")) is int and event["transportGeneration"] >= 0]
    if not callbacks:
        raise Incomplete("app-volume baseline has no actual complete upstream model/session callback")
    feedback = display_feedback(runner.replay.events,after_ns=0,before_ns=time.monotonic_ns())
    if (not feedback or feedback[-1]["main_volume"] != before_model["mainVolume"]
            or feedback[-1]["mute_volume"] != before_model["mutedVolume"]):
        raise Incomplete("app-volume baseline lacks the actual complete current-pair and mute feedback")
    owner = _Owner(runner,driver,before_model)
    baseline = owner.capture("original_app_volume")
    owner.value.update(original=baseline["fields"]["app_volume"],baseline=baseline,
        generation=callbacks[-1]["transportGeneration"],start_event_index=len(runner.replay.events))
    owner.value["detector_muted"] = feedback[-1]["muted"]
    owner.save()
    failure = None
    try:
        for target in all_levels(owner.value["original"]):
            owner.change(target)
    except BaseException as exc:
        failure = exc
        owner.value["collection_error"] = type(exc).__name__
        for intent in owner.value["intents"]:
            if "closed_ns" not in intent:
                owner.close_intent(intent)
        owner.save()
    finally:
        try:
            current = owner.cleanup_dialog()
            if current["fields"]["app_volume"] != owner.value["original"]:
                owner.change(owner.value["original"],restoring=True)
            current = owner.capture("restored_app_volume",independence=False)
            if current["fields"]["app_volume"] != owner.value["original"]:
                raise Incomplete("original app/system volume remains unverified")
            owner.value["restoration"] = "verified"
            owner.save()
        except BaseException as exc:
            for intent in owner.value["intents"]:
                if "closed_ns" not in intent:
                    owner.close_intent(intent)
            owner.value.update(restoration="unverified",restore_error=type(exc).__name__)
            owner.save()
            if failure is None:
                raise
    latest = next((row["action"] for row in reversed(owner.value["intents"]) if "action" in row),None)
    owner.value.update(end_event_index=len(runner.replay.events),closed_ns=time.monotonic_ns())
    owner.save()
    if latest is not None:
        try:
            _pump(runner)
            owner.value.update(end_event_index=len(runner.replay.events),closed_ns=time.monotonic_ns())
            final = grade_independence(runner.replay.events,latest,before_model,
                start_event_index=owner.value["start_event_index"],end_event_index=owner.value["end_event_index"],
                generation=owner.value["generation"],muted=owner.value["detector_muted"],deadline_ns=owner.value["closed_ns"])
        except Exception as exc:
            final = {"result":"INCOMPLETE","reason":"final replay observation failed","error":type(exc).__name__}
        owner.value["final_independence"] = final
        owner.save()
        if final["result"] != "PASS" and (failure is None or final["result"] == "FAIL"):
            failure = (BehaviorFailure if final["result"] == "FAIL" else Incomplete)(final.get("reason","app-volume incomplete"))
    if failure:
        raise failure
    return {"check":CHECK,"result":"PASS","levels":all_levels(owner.value["original"]),
            "restoration":"verified","evidence":RECOVERY_FILE,
            "scope":"fresh reopened app/system widget at all 16 levels; detector pair/model and mute remain independent"}
