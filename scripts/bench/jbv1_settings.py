"""Scoped JBV1 preference evidence and recovery policy for the shared bench.

The caller owns navigation and once-only native controls. This module owns
selected values, original XML, durable intents and independent readbacks. It
does not export or restore the app database or unobserved preferences.
"""
from __future__ import annotations

from copy import deepcopy
import base64
import hashlib
import json
import os
from pathlib import Path
import re
from types import SimpleNamespace

from behavior_state import BehaviorFailure, Incomplete, atomic_json


PACKAGE = "com.johnboysoftware.jbv1"
RECOVERY_FILE = "jbv1-settings-recovery.json"
FIELD_TITLES = {"v1_priority_enabled": "V1 priority enabled",
                "v1_mute_button_action": "V1 mute button action"}
BINDING_KEYS = ("identity", "serial", "boot_id", "package", "version_name", "version_code",
                "observation_backend", "observer_apk_sha256")


def _descendants(nodes, parent):
    result = []
    for index, node in enumerate(nodes):
        current, seen = node.parent_index, set()
        while current is not None:
            if type(current) is not int or current < 0 or current >= index or current in seen:
                raise Incomplete("JBV1 preference capture has invalid hierarchy ancestry")
            if current == parent:
                result.append(index)
                break
            seen.add(current)
            current = nodes[current].parent_index
    return result


def _original_nodes(snapshot):
    from android import AndroidError, parse_ui

    try:
        nodes = parse_ui(snapshot.raw_xml)
    except AndroidError as exc:
        raise Incomplete("JBV1 settings original hierarchy is malformed") from exc
    if (not snapshot.foreground_activity.startswith(PACKAGE + "/")
            or any(node.attributes.get("observation-role") for node in nodes)):
        raise Incomplete("JBV1 settings require an actual full app hierarchy")
    return nodes


def read_settings_page(snapshot):
    """Read actual General/V1 rows, preserving selected and unrelated values."""
    nodes = _original_nodes(snapshot)
    def unique(resource):
        matches = [i for i,node in enumerate(nodes)
                   if node.resource_id == PACKAGE+":id/"+resource and node.package == PACKAGE and node.visible]
        if len(matches) != 1:
            raise Incomplete("JBV1 settings page control is missing or ambiguous")
        return matches[0]
    toolbar, recycler = unique("toolbar"), unique("recycler_view")
    if sum(nodes[i].visible and nodes[i].text == "V1" for i in _descendants(nodes,toolbar)) != 1:
        raise Incomplete("JBV1 settings page is not the observed V1 preference page")
    if any(sum(node.package == PACKAGE and node.visible and node.resource_id == "android:id/title"
               and node.text == title for node in nodes) != 1 for title in FIELD_TITLES.values()):
        raise Incomplete("JBV1 selected preference title is missing or ambiguous")
    observed,controls = {},{}
    for row in [i for i,node in enumerate(nodes) if node.parent_index == recycler]:
        members = [nodes[i] for i in _descendants(nodes,row)]
        titles = [node for node in members if node.package == PACKAGE and node.visible
                  and node.resource_id == "android:id/title"]
        if len(titles) != 1 or not titles[0].text:
            continue
        title = titles[0].text
        switches = [node for node in members if node.attributes.get("checkable") == "true"]
        summaries = [node for node in members if node.package == PACKAGE and node.visible
                     and node.resource_id == "android:id/summary"]
        value = {}
        if switches:
            if (len(switches) != 1 or switches[0].package != PACKAGE or not switches[0].visible
                    or switches[0].attributes.get("checked") not in ("true","false")):
                raise Incomplete("JBV1 preference row lacks one explicit visible checked value")
            value["checked"] = switches[0].checked
        if summaries:
            if len(summaries) != 1:
                raise Incomplete("JBV1 preference row summary is ambiguous")
            value["summary"] = summaries[0].text
        if value:
            if title in observed:
                raise Incomplete("JBV1 preference title is duplicated")
            observed[title] = value
            controls[title] = bool(nodes[row].enabled and titles[0].enabled
                                   and (not switches or switches[0].enabled))
    values = {}
    for field,title in FIELD_TITLES.items():
        row = observed.get(title,{})
        key = "checked" if field == "v1_priority_enabled" else "summary"
        if key not in row or (key == "summary" and not row[key]):
            raise Incomplete("JBV1 selected preference is missing or partial")
        values[field] = row[key]
    return {"scope":"General/V1 selected fields and other captured row values",
            "values":values,"observed":observed,"enabled":controls,
            "foreground_activity":snapshot.foreground_activity}


def read_mute_action_dialog(snapshot):
    """Read the complete observed choice dialog without selecting an option."""
    nodes = _original_nodes(snapshot)
    titles = [node for node in nodes if node.package == PACKAGE and node.visible
              and node.resource_id == PACKAGE+":id/alertTitle"]
    options = [node for node in nodes if node.package == PACKAGE and node.resource_id == "android:id/text1"]
    lists = [index for index,node in enumerate(nodes) if node.package == PACKAGE and node.visible
             and node.resource_id == PACKAGE+":id/select_dialog_listview"]
    members = {index for index in _descendants(nodes,lists[0])} if len(lists) == 1 else set()
    if (len(titles) != 1 or titles[0].text != FIELD_TITLES["v1_mute_button_action"] or len(options) < 2
            or len(lists) != 1 or any(index not in members for index,node in enumerate(nodes) if node in options)
            or any(not node.visible or not node.enabled or not node.text
                   or node.class_name != "android.widget.CheckedTextView"
                   or node.attributes.get("checkable") != "true"
                   or node.attributes.get("checked") not in ("true","false") for node in options)
            or len({node.text for node in options}) != len(options)
            or sum(node.checked for node in options) != 1):
        raise Incomplete("JBV1 mute-action choice dialog is missing, partial or ambiguous")
    return {"scope":"complete captured mute-action options","options":[node.text for node in options],
            "selected":next(node.text for node in options if node.checked),
            "foreground_activity":snapshot.foreground_activity}


def _binding(value):
    if (not isinstance(value,dict) or any(key not in value for key in BINDING_KEYS)
            or value["package"] != PACKAGE
            or any(not isinstance(value[key],str) or not value[key]
                   for key in BINDING_KEYS if key != "identity")
            or not isinstance(value["identity"],dict)
            or any(not isinstance(value["identity"].get(key),str) or not value["identity"][key]
                   for key in ("git","image")) or value["observation_backend"] != "observer"
            or re.fullmatch(r"[a-f0-9]{64}",value["observer_apk_sha256"]) is None):
        raise Incomplete("JBV1 settings identity binding is incomplete")
    result = {key:deepcopy(value[key]) for key in BINDING_KEYS}
    result["identity"] = {key:value["identity"][key] for key in ("git","image")}
    return result


class SettingsJournal:
    """Durable policy owner; navigation and inputs remain in the shared runner."""
    def __init__(self, directory, value):
        self.directory, self.path = Path(directory), Path(directory)/RECOVERY_FILE
        self.value = value

    @classmethod
    def create(cls, directory, *, binding, baseline_snapshot, after_ns, enum_choices=None):
        choices = enum_choices or {}
        if (not isinstance(choices,dict) or any(field != "v1_mute_button_action"
                or not isinstance(options,(list,tuple)) or len(options) < 2
                or any(not isinstance(option,str) or not option for option in options)
                or len(set(options)) != len(options) for field,options in choices.items())):
            raise Incomplete("JBV1 enum policy requires an explicit distinct observed option set")
        owner = cls(directory,{"schema":1,"binding":_binding(binding),"enum_choices":deepcopy(enum_choices or {}),
                               "captures":[],"intents":[],"verification":{},"restoration":"required"})
        if owner.path.exists():
            raise Incomplete("JBV1 settings ownership journal already exists")
        evidence = owner._capture(baseline_snapshot,binding,after_ns,"baseline")
        owner.value["baseline"] = evidence
        owner._save()
        return owner

    @classmethod
    def load(cls, directory, *, binding):
        path = Path(directory)/RECOVERY_FILE
        value = json.loads(path.read_text())
        if (value.get("schema") != 1 or value.get("binding") != _binding(binding)
                or not value.get("baseline") or not isinstance(value.get("captures"),list)
                or not value["captures"] or value["baseline"] != value["captures"][0]
                or not isinstance(value.get("intents"),list)):
            raise Incomplete("JBV1 settings recovery identity changed")
        for capture in value["captures"]:
            relative = Path(capture["xml_path"])
            if relative.is_absolute() or ".." in relative.parts:
                raise Incomplete("JBV1 settings capture path escapes its owned run")
            raw = (Path(directory)/relative).read_bytes()
            reader = read_mute_action_dialog if capture.get("kind") == "enum_dialog" else read_settings_page
            fields = reader(SimpleNamespace(raw_xml=raw.decode(),
                foreground_activity=capture["fields"]["foreground_activity"]))
            if hashlib.sha256(raw).hexdigest() != capture["xml_sha256"] or fields != capture["fields"]:
                raise Incomplete("JBV1 settings original XML or derived projection changed")
        return cls(directory,value)

    @property
    def baseline(self):
        return deepcopy(self.value["baseline"])

    def _save(self):
        atomic_json(self.path,self.value)

    def _capture(self, snapshot, binding, after_ns, label, *, kind="settings"):
        if (_binding(binding) != self.value["binding"] or snapshot.boot_id != binding["boot_id"]
                or snapshot.observation_backend != binding["observation_backend"]
                or snapshot.observer_apk_sha256 != binding["observer_apk_sha256"]):
            raise Incomplete("JBV1 settings capture identity changed")
        start,end = snapshot.host_start_ns,snapshot.host_end_ns
        previous = self.value["captures"][-1]["host_bounds_ns"][1] if self.value["captures"] else -1
        if (any(type(value) is not int for value in (start,end,after_ns))
                or after_ns < 0 or start < after_ns or start <= previous or end < start):
            raise Incomplete("JBV1 settings capture is stale or has invalid bounds")
        reader = read_mute_action_dialog if kind == "enum_dialog" else read_settings_page
        fields = reader(snapshot)
        if (self.value.get("baseline") and fields["foreground_activity"]
                != self.value["baseline"]["fields"]["foreground_activity"]):
            raise Incomplete("JBV1 settings activity differs from the original page")
        raw = snapshot.raw_xml.encode()
        folder = self.directory/"jbv1"/"settings"
        folder.mkdir(parents=True,exist_ok=True)
        path = folder/f"capture-{len(self.value['captures'])+1:05d}.xml"
        with path.open("xb") as output:
            output.write(raw)
            output.flush()
            os.fsync(output.fileno())
        path.chmod(0o600)
        descriptor = os.open(folder,os.O_RDONLY)
        try:
            os.fsync(descriptor)
        finally:
            os.close(descriptor)
        evidence = {"label":label,"kind":kind,"host_bounds_ns":[start,end],"xml_path":str(path.relative_to(self.directory)),
                    "xml_sha256":hashlib.sha256(raw).hexdigest(),"fields":fields}
        self.value["captures"].append(evidence)
        self.value["restoration"] = "required"
        self._save()
        return evidence

    def _compare_unrelated(self, fields):
        changed = {FIELD_TITLES[intent["field"]] for intent in self.value["intents"]}
        for title,value in self.value["baseline"]["fields"]["observed"].items():
            if title not in changed and fields["observed"].get(title) != value:
                raise Incomplete("JBV1 unowned observed preference changed or is no longer readable")

    def intent(self, field, target, snapshot, *, binding, after_ns, restoring=False):
        if field not in FIELD_TITLES:
            raise Incomplete("JBV1 settings field is outside the selected ownership scope")
        if field == "v1_priority_enabled":
            admitted = type(target) is bool
        else:
            choices = self.value["enum_choices"].get(field,())
            admitted = isinstance(target,str) and target in choices
        if not admitted:
            raise Incomplete("JBV1 intended preference value has no admitted control policy")
        capture = self._capture(snapshot,binding,after_ns,"before_restore" if restoring else "before_change")
        fields = capture["fields"]
        self._compare_unrelated(fields)
        current = fields["values"][field]
        if fields["enabled"].get(FIELD_TITLES[field]) is not True:
            raise Incomplete("JBV1 selected preference is disabled")
        original = self.value["baseline"]["fields"]["values"][field]
        owned = [original]+[row["target"] for row in self.value["intents"] if row["field"] == field]
        if current not in owned or (restoring and target != original):
            raise Incomplete("JBV1 preference no longer equals an original or owned intended value")
        if current == target:
            raise Incomplete("JBV1 preference already equals the target; no input is authorized")
        record = {"id":len(self.value["intents"])+1,"field":field,"before":current,"target":target,
                  "kind":"restore" if restoring else "change","capture":capture["xml_path"],"status":"intent_recorded"}
        self.value["intents"].append(record)
        self.value["restoration"] = "required"
        self.value["verification"] = {}
        self._save()
        return deepcopy(record)

    def authorize_enum_dialog(self, intent_id, snapshot, *, binding, after_ns):
        record = next((row for row in self.value["intents"] if row["id"] == intent_id),None)
        if record is None or record["field"] != "v1_mute_button_action" or record.get("enum_dialog"):
            raise Incomplete("JBV1 enum dialog has no unconsumed owned intent")
        capture = self._capture(snapshot,binding,after_ns,"before_enum_choice",kind="enum_dialog")
        fields = capture["fields"]
        choices = self.value["enum_choices"].get(record["field"],())
        if (fields["options"] != list(choices) or fields["selected"] != record["before"]
                or record["target"] == fields["selected"]):
            raise Incomplete("JBV1 enum dialog does not show the owned current value and admitted options")
        record["enum_dialog"] = capture["xml_path"]
        record["enum_context"] = [{"package":PACKAGE,"resource_id":PACKAGE+":id/alertTitle",
            "text":FIELD_TITLES[record["field"]],"visible":True}]+[
                {"package":PACKAGE,"resource_id":"android:id/text1","text":option,
                 "class_name":"android.widget.CheckedTextView","visible":True,"checked":option == record["before"]}
                for option in fields["options"]]
        self._save()
        return {"intent_id":intent_id,"dialog_capture":capture["xml_path"],"resource_id":"android:id/text1",
                "text":record["target"],"checked":False,"context":deepcopy(record["enum_context"])}

    def readback(self, intent_id, snapshot, *, binding, action, after_ns):
        record = next((row for row in self.value["intents"] if row["id"] == intent_id),None)
        receipt = action.get("control_receipt") or {}
        bounds = action.get("host_bounds_ns") or ()
        source = next((row for row in self.value["captures"]
                       if record and row["xml_path"] == record.get("enum_dialog",record["capture"])),None)
        if (record is None or not isinstance(receipt,dict) or not isinstance(bounds,(list,tuple))
                or len(bounds) != 2 or any(type(value) is not int for value in bounds)
                or source is None or bounds[0] < source["host_bounds_ns"][1]
                or bounds[1] < bounds[0] or snapshot.host_start_ns < bounds[1]
                or action.get("boot_id") != binding["boot_id"]
                or receipt.get("boot_id") != binding["boot_id"]
                or receipt.get("observer_apk_sha256") != binding["observer_apk_sha256"]
                or receipt.get("anchor_package") != PACKAGE
                or any(receipt.get(key) is not True for key in ("response_admitted","action_attempted","accepted"))):
            raise Incomplete("JBV1 settings readback lacks a causal accepted native input")
        if record["field"] == "v1_priority_enabled":
            if (action.get("input_method") != "semantic_click" or receipt.get("control_action") != "click"
                    or receipt.get("target_role") != "checkable" or receipt.get("target_checkable") != "true"
                    or receipt.get("target_resource_id") != PACKAGE+":id/switchWidget"
                    or receipt.get("target_package") != PACKAGE or receipt.get("target_checked") != str(record["before"]).lower()
                    or receipt.get("anchor_resource_id") != "android:id/title"
                    or receipt.get("anchor_text") != FIELD_TITLES[record["field"]]
                    or receipt.get("expected_checked") is not record["before"]
                    or receipt.get("guard_checked") != str(record["before"]).lower()):
                raise Incomplete("JBV1 settings input did not guard the original checked state")
        else:
            if (action.get("input_method") != "validated_touch" or receipt.get("control_action") != "validated_touch"
                    or not record.get("enum_dialog") or receipt.get("anchor_resource_id") != "android:id/text1"
                    or receipt.get("anchor_text") != record["target"] or receipt.get("target_role") != "choice"
                    or receipt.get("target_resource_id") != "android:id/text1" or receipt.get("target_text") != record["target"]
                    or receipt.get("target_package") != PACKAGE or receipt.get("target_checked") != "false"
                    or receipt.get("target_checkable") != "true" or receipt.get("expected_checked") is not False
                    or receipt.get("guard_checked") != "false" or receipt.get("context_validated") != "true"
                    or receipt.get("context_count") != str(len(record["enum_context"]))
                    or receipt.get("choice_count") != str(len(record["enum_context"])-1)
                    or any(receipt.get(key) != "1" for key in ("down_attempts","up_attempts"))
                    or any(receipt.get(key) != "true" for key in ("down_accepted","up_accepted"))):
                raise Incomplete("JBV1 settings enum input did not select the admitted guarded option")
            try:
                payload = json.loads(base64.b64decode(receipt["request_target_base64"],validate=True))
                context = payload["context"]
                valid_context = (len(context) == len(record["enum_context"]) and
                    all(item["selector"] == expected and ("checked" not in expected or
                        item["checkable"] is True and item["checked"] is expected["checked"])
                        for item,expected in zip(context,record["enum_context"])))
            except (KeyError,ValueError,TypeError):
                valid_context = False
            if not valid_context:
                raise Incomplete("JBV1 enum input context differs from the original authorized dialog")
        capture = self._capture(snapshot,binding,after_ns,"readback")
        self._compare_unrelated(capture["fields"])
        record.update(action=deepcopy(action),readback=capture["xml_path"],status="readback_mismatch")
        self._save()
        if capture["fields"]["values"][record["field"]] != record["target"]:
            raise BehaviorFailure("JBV1 changed preference does not match its intended readback")
        record["status"] = "verified"
        self._save()
        return {"result":"PASS","field":record["field"],"value":record["target"],"evidence":capture["xml_path"]}

    def recovery_plan(self, snapshot, *, binding, after_ns):
        capture = self._capture(snapshot,binding,after_ns,"recovery_read")
        self._compare_unrelated(capture["fields"])
        result = []
        for field in dict.fromkeys(row["field"] for row in self.value["intents"]):
            original = self.value["baseline"]["fields"]["values"][field]
            current = capture["fields"]["values"][field]
            owned = [original]+[row["target"] for row in self.value["intents"] if row["field"] == field]
            if current not in owned:
                raise Incomplete("JBV1 recovery refuses an unowned preference value")
            if current != original:
                result.append({"field":field,"before":current,"target":original})
        return result

    def verify_intended(self, snapshot, *, binding, after_ns):
        """Verify saved target values after the caller's actual cold restart."""
        capture = self._capture(snapshot,binding,after_ns,"intended_restarted")
        self._compare_unrelated(capture["fields"])
        expected = deepcopy(self.value["baseline"]["fields"]["values"])
        for intent in self.value["intents"]:
            if intent["status"] != "verified":
                raise Incomplete("JBV1 saved-target verification lacks a completed setting transaction")
            expected[intent["field"]] = intent["target"]
        if capture["fields"]["values"] != expected:
            self.value["intended_persistence"] = {"result":"FAIL","capture":capture["xml_path"],"expected":expected}
            self._save()
            raise BehaviorFailure("JBV1 intended preferences did not survive the independently observed restart")
        self.value["intended_persistence"] = {"result":"PASS","capture":capture["xml_path"],"expected":expected}
        self._save()
        return deepcopy(self.value["intended_persistence"])

    def verify_restored(self, snapshot, *, binding, after_ns, phase):
        if phase not in ("reopened","restarted"):
            raise Incomplete("JBV1 restoration verification phase is unknown")
        capture = self._capture(snapshot,binding,after_ns,phase)
        baseline = self.value["baseline"]["fields"]
        if (capture["fields"]["values"] != baseline["values"]
                or any(capture["fields"]["observed"].get(title) != value for title,value in baseline["observed"].items())):
            raise Incomplete("JBV1 original selected or unrelated observed preferences are not restored")
        self.value["verification"][phase] = capture["xml_path"]
        if set(self.value["verification"]) == {"reopened","restarted"}:
            self.value["restoration"] = "verified"
        self._save()
        return self.value["restoration"]
