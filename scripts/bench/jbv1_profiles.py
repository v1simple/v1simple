"""Preserving generated-profile editor route through the shared behavior Runner."""
from __future__ import annotations

import base64
import binascii
import hashlib
import json
import time
from copy import deepcopy
from pathlib import Path
from types import SimpleNamespace

from android import AndroidDevice, Selector, parse_ui
from behavior_state import BehaviorFailure, Incomplete, atomic_json
from jbv1 import (
    SELECTED_APP_BUILD,
    PACKAGE,
    SUPPORTED_VERSION,
    Jbv1Driver,
    _bounds,
    _disconnected_main,
    _identity,
    _prepare_awake,
    _pump,
    _require_pass,
    _selector,
    read_v1_fields,
)
from jbv1 import RECOVERY_FILE as APP_RECOVERY_FILE
from jbv1_controls import _command_valid
from jbv1_profile_contract import CF_TARGET, _association, _save_context, grade_profile_save
from jbv1_profile_options import (LASER, ProfileChoiceOption, other_values, valid_value,
    record_matches, require_option, select_option)
from jbv1_profile_editor import (
    CATALOG_ACTIVITY,
    EDITOR_ACTIVITY,
    GENERATED_KEY,
    ProfileNavigation,
    admit_profile_baseline,
    admit_sorter_inventory,
    complete_association,
    read_profile_catalog,
    read_profile_editor,
    verify_profile_return,
    verify_sorter_inventory,
)
from jbv1_programming import (
    _latest_model,
)
from jbv1_programming import _Navigation as SharedNavigation
from jbv1_programming_contract import (
    MUTATIONS,
    _exact,
    _model,
    _native_input,
)

RECOVERY_FILE = "jbv1-profiles-recovery.json"
SNAPSHOT_CHECK = "jbv1_profile_snapshot"
CHECK = "jbv1_profile_laser_write"
RESTORATION_CHECK = "jbv1_profile_restoration"
LIFECYCLE_CHECK = "jbv1_profile_lifecycle"
CHECKS = (SNAPSHOT_CHECK, CHECK, RESTORATION_CHECK, LIFECYCLE_CHECK, "jbv1_android_restoration")


def load_detector_model(value, *, expected_sha256=None):
    """Admit an explicit caller-supplied controlled model, never a private default."""
    from jbv1_sweep_contract import _sweeps
    path = Path(value).expanduser().absolute()
    if path.is_symlink() or not path.is_file():
        raise ValueError("detector-model must name an original regular JSON file")
    raw = path.read_bytes()
    digest = hashlib.sha256(raw).hexdigest()
    if expected_sha256 is not None and digest != expected_sha256:
        raise ValueError("detector-model input changed after admission")
    try:
        data = json.loads(raw)
        if not isinstance(data, dict):
            raise TypeError()
        if "original_model" in data:
            if "schemaVersion" in data:
                raise ValueError()
            model, selected = data["original_model"], "original_model envelope"
        else:
            model, selected = data, "canonical detector model"
        model = _model(model)
        _sweeps(model)
        if (set(model) != {"schemaVersion", "v1Version", "mode", "mainVolume", "mutedVolume",
                "savedMainVolume", "savedMutedVolume", "userBytes", "sweepDefinitions"}
                or model["userBytes"] != [127,255,255,255,255,255] or model["mode"] != 56):
            raise ValueError()
    except (ValueError, TypeError, KeyError) as exc:
        raise ValueError("detector-model must contain the complete selected V4.1038 7F/Advanced-Logic two-slot model") from exc
    return {"model": model, "source": {"path": str(path), "sha256": digest, "size_bytes": len(raw),
             "format": selected, "authority": "caller-supplied controlled fixture; fresh actual baseline remains required"}}


SCOPE = "generated-profile front Laser Save/off/on; original six bytes/mode/sweep association and named profiles; generated usage/selection metadata may change"
def option_scope(option=LASER):
    option = require_option(option)
    sequence = ("Save/each-nonoriginal-choice/original-return" if type(option) is ProfileChoiceOption
                else "Save/invert/original-return" if option.inverse else "Save/off/on")
    return "generated-profile " + option.label + " " + sequence + "; original six bytes/mode/sweep association and named profiles; generated usage/selection metadata may change"


def profile_checks(option=LASER):
    option = require_option(option)
    return (SNAPSHOT_CHECK, CHECK if option is LASER else "jbv1_profile_" + option.key.replace("-", "_") + "_write",
            RESTORATION_CHECK, LIFECYCLE_CHECK, "jbv1_android_restoration")


SAVE_TARGET = {"package": PACKAGE, "resource_id": PACKAGE+":id/btSave", "text": "SAVE",
               "class_name": "android.widget.Button", "visible": True}


def owned_save_source(intent, observations, *, option=LASER):
    option = require_option(option)
    if ("option" in intent and not record_matches(intent["option"], option)) or ("option" not in intent and option is not LASER):
        return None
    action = intent.get("action", {})
    before = intent["before_ui"]
    if (not _bounds(action.get("host_bounds_ns"))
            or not intent["pending_ns"] <= action["host_bounds_ns"][0] <= action["host_bounds_ns"][1] <= intent["receipt_deadline_ns"]):
        return None
    source = _native_input(before, action, observations, SAVE_TARGET)
    if source is None:
        receipt = action.get("control_receipt") or {}
        sources = [row for row in observations if row.get("source_id") == action.get("source_id")]
        if (len(sources) != 1 or action.get("outcome") != "error" or action.get("error_code") != "uncertain_dispatch"
                or receipt.get("response_admitted") is not False or action.get("input_method") != "semantic_click"
                or action.get("target", {}).get("resource_id") != PACKAGE+":id/btSave"
                or any(action.get(key) != before.get(key) for key in ("session_id", "boot_id"))
                or receipt.get("observer_apk_sha256") != before.get("observer_apk_sha256")):
            return None
        source = sources[0]
        raw = action.get("raw_source") or {}
        if (raw.get("sha256") != source.get("ui_xml_sha256") or raw.get("host_bounds_ns") != source.get("host_bounds_ns")
                or raw.get("boot_id") != before.get("boot_id") or raw.get("foreground_activity") != source.get("foreground_activity")
                or source["host_bounds_ns"][1] > action.get("host_bounds_ns", [0])[0]):
            return None
        try:
            payload = json.loads(base64.b64decode(receipt["request_target_base64"], validate=True))
            target = payload["path"][0]
            if (not _exact(payload["selector"], SAVE_TARGET) or payload["target_steps"] != 0
                    or any(target.get(key) != val for key, val in (("package", PACKAGE),
                        ("resource-id", PACKAGE+":id/btSave"), ("text", "SAVE"), ("class", "android.widget.Button")))):
                return None
        except (ValueError, TypeError, KeyError, IndexError, binascii.Error):
            return None
    original = intent["before_model"]
    if (any(source.get(key) != before.get(key) for key in ("session_id", "boot_id", "package", "observer_apk_sha256"))
            or source.get("foreground_activity") != EDITOR_ACTIVITY
            or source.get("fields", {}).get("screen") != "programming"
            or source.get("fields", {}).get("name") != "Unknown"
            or not _exact(source["fields"].get(option.field), intent["enabled"])
            or not _exact(source["fields"].get("user_bytes"), intent["target_user_bytes"])
            or source["fields"].get("profile_mode") != 3 or original.get("mode") != 56
            or not _save_context(action, intent["enabled"], 3,
                require_native_admission=action.get("outcome") != "error", option=option)):
        return None
    return source


def read_fields(snapshot, *, option=LASER, association_peek=False):
    if snapshot.foreground_activity == EDITOR_ACTIVITY:
        return read_profile_editor(snapshot, option=option, association_peek=association_peek)
    if snapshot.foreground_activity == CATALOG_ACTIVITY:
        return {"screen": "profiles_catalog", "catalog": read_profile_catalog(snapshot)}
    fields = read_v1_fields(snapshot)
    nodes = parse_ui(snapshot.raw_xml)
    labels = [node for node in nodes if _selector("tvProfileSweeps").matches(node)]
    if len(labels) == 1:
        fields["programming_profile_label"] = labels[0].text
    label = {PACKAGE+"/.MainActivity": "Profiles", PACKAGE+"/.V1Screen": "PROFILES"}.get(snapshot.foreground_activity)
    menus = [node for node in nodes if label is not None and _selector("tvProfiles", text=label).matches(node)]
    fields["profiles_menu_visible"] = len(menus) == 1
    fields["profiles_menu_text"] = menus[0].text if len(menus) == 1 else None
    return fields


class Navigation(SharedNavigation):
    def __init__(self, runner, driver, proof, path, *, option=LASER):
        super().__init__(runner, driver, proof, path)
        self.option = require_option(option)

    def catalog(self, *, deadline_ns):
        row = self.driver.observe("before_profiles_navigation", deadline_ns=deadline_ns)
        if row["fields"].get("screen") == "profiles_catalog":
            return row
        if row["fields"].get("screen") == "programming":
            action = self.driver.tap("leave_profile_editor_without_save", Selector(package=PACKAGE,
                class_name="android.widget.ImageButton", content_desc="Navigate up", visible=True))
            self.save()
            return self.wait({"screen": "profiles_catalog"}, "profiles_catalog_from_editor",
                             start_ns=action["host_bounds_ns"][1], deadline_ns=deadline_ns)
        resource, text = ("btOptions", "Menu") if row["fields"].get("screen") == "main" else ("ivSettings", None)
        action = self.driver.semantic_click("open_profiles_menu", _selector(resource, **({"text": text} if text else {})))
        self.save()
        menu = self.wait({"profiles_menu_visible": True}, "profiles_menu", start_ns=action["host_bounds_ns"][1], deadline_ns=deadline_ns)
        action = self.driver.semantic_click("open_profiles_catalog", _selector("tvProfiles", text=menu["fields"]["profiles_menu_text"]))
        self.save()
        return self.wait({"screen": "profiles_catalog"}, "profiles_catalog", start_ns=action["host_bounds_ns"][1], deadline_ns=deadline_ns)

    def leave_catalog(self, *, deadline_ns, connected=True):
        action = self.driver.tap("leave_profiles_catalog", Selector(package=PACKAGE,
            class_name="android.widget.ImageButton", content_desc="Navigate up", visible=True))
        self.save()
        return self.wait({"screen": "v1" if connected else "main", "connected": connected}, "profile_dispatch_main",
                         start_ns=action["host_bounds_ns"][1], deadline_ns=deadline_ns)

    def editor(self, *, deadline_ns, key=GENERATED_KEY):
        self.last_profile_catalog = self.catalog(deadline_ns=deadline_ns)
        action = ProfileNavigation(self.driver).open_profile(key)
        self.save()
        return self.wait({"screen": "programming", "profile_editor": True, "name": key[:-3]},
                         "generated_profile_editor", start_ns=action["host_bounds_ns"][1], deadline_ns=deadline_ns)

    def inventory(self, model, *, deadline_ns):
        before = self.catalog(deadline_ns=deadline_ns)["fields"]["catalog"]
        entries = []
        for row in before:
            if row["name"].endswith(".G2"):
                observed = self.editor(deadline_ns=deadline_ns, key=row["name"])
                entries.append({"catalog_name": row["name"], "witness": deepcopy(observed)})
        after = self.catalog(deadline_ns=deadline_ns)["fields"]["catalog"]
        return admit_sorter_inventory(before, entries, model, after_catalog=after, option=self.option)

    def association(self, before, *, deadline_ns):
        if before["fields"].get("sweep_association"):
            return {"witness": before, "fields": before["fields"], "association_witness": None}
        if before["fields"]["checked"]["cbCustomFrequencies"] is not False:
            raise Incomplete("association reveal requires original CF disabled")
        original_reader = self.driver.read_fields
        self.driver.read_fields = lambda snapshot: read_fields(snapshot, option=self.option, association_peek=True)
        try:
            checkbox = Selector(**CF_TARGET)
            action = self.driver.semantic_click("reveal_profile_association", checkbox, expected_checked=False, checkable_target=True, value=True)
            reveal_action = deepcopy(action)
            self.save()
            revealed = self.wait({"screen": "programming", "sweep_association": "Current"}, "profile_association_visible",
                                 start_ns=action["host_bounds_ns"][1], deadline_ns=deadline_ns)
            action = self.driver.semantic_click("revert_profile_association_reveal", checkbox, expected_checked=True, checkable_target=True, value=False)
            self.save()
            restored = self.wait({"screen": "programming", "user_bytes": before["fields"]["user_bytes"]}, "profile_association_reverted",
                                 start_ns=action["host_bounds_ns"][1], deadline_ns=deadline_ns)
        finally:
            self.driver.read_fields = original_reader
        fields = complete_association(before["fields"], revealed["fields"], restored["fields"])
        return {"witness": before, "restored_witness": restored, "fields": fields,
                "association_witness": [deepcopy(row) for row in (before, revealed, restored)],
                "association_actions": [reveal_action, deepcopy(action)]}

    def reopened(self, label, *, deadline_ns, expected_model):
        wire = self.reconnect(label, deadline_ns=deadline_ns, expected_model=expected_model)
        editor = self.editor(deadline_ns=deadline_ns)
        logical = self.association(editor, deadline_ns=deadline_ns)
        return {"wire": wire, "editor": logical, "catalog": deepcopy(self.last_profile_catalog)}


class Owner:
    def __init__(self, runner, navigation, initial, catalog, logical, binding, *, option=LASER):
        self.option = require_option(option)
        self.runner, self.navigation, self.driver = runner, navigation, navigation.driver
        if getattr(navigation, "option", LASER) is not option:
            raise Incomplete("profile navigation and recovery option disagree")
        inventory = navigation.proof.get("sorter_inventory")
        if option is not LASER and (not isinstance(inventory, dict) or not record_matches(inventory.get("option"), option)):
            raise Incomplete("selected option lacks its complete future-target matcher inventory")
        self.original = deepcopy(initial["model"])
        if option is not LASER:
            admitted = admit_sorter_inventory(inventory["catalog"], inventory["entries"], self.original,
                after_catalog=catalog, option=option)
            if not _exact(admitted, inventory):
                raise Incomplete("selected option inventory projection changed before ownership")
        self.path = Path(runner.directory)/RECOVERY_FILE
        if self.path.exists():
            raise Incomplete("programming recovery owner already exists")
        self.data = {"schema": 1, "binding": binding, "scope": option_scope(option),
            "option": option.record(), "original_model": self.original,
            "baseline": deepcopy(initial), "catalog_baseline": deepcopy(catalog),
            "profile_baseline": admit_profile_baseline(catalog, logical["fields"], self.original),
            "sorter_inventory": deepcopy(navigation.proof.get("sorter_inventory")),
            "anchor_index": navigation.proof["upstream_anchor_index"], "generation": initial["wire"]["transport_generation"],
            "intents": [], "restoration": "required", "collection_completed": False,
            "full_byte_app_database_restoration": False}
        self.save()

    def save(self):
        self.data.update(observations=deepcopy(self.driver.observations), actions=deepcopy(self.driver.actions))
        atomic_json(self.path, self.data)
        self.navigation.proof["profile_programming"] = deepcopy(self.data)
        self.navigation.save()

    def current(self, events=None):
        if not record_matches(self.data.get("option"), self.option):
            raise Incomplete("profile recovery descriptor changed")
        if events is None:
            _pump(self.runner)
            events = self.runner.replay.events
        anchor = events[self.data["anchor_index"]]
        model, sequence, when = deepcopy(self.original), anchor["commandSequence"], anchor["hostMonotonicNs"]
        for index, row in enumerate(events[self.data["anchor_index"]+1:], self.data["anchor_index"]+1):
            if row.get("state") == "session_transport" and row.get("active") is not True:
                raise Incomplete("profile source owner retired before normal stop")
            if row.get("state") != "detector_command":
                continue
            if (type(row.get("transportGeneration")) is not int or row["transportGeneration"] != self.data["generation"]
                    or type(row.get("commandSequence")) is not int or row["commandSequence"] != sequence+1
                    or type(row.get("hostMonotonicNs")) is not int or row["hostMonotonicNs"] < when):
                raise Incomplete("profile source order or generation changed")
            if row.get("commandID") in {0x13, 0x36}:
                matches = []
                for intent in self.data["intents"]:
                    action = intent.get("action", {})
                    if (intent["event_start_index"] <= index and owned_save_source(intent, self.driver.observations, option=self.option) is not None
                            and action.get("input_method") == "semantic_click"
                            and action.get("target", {}).get("resource_id") == PACKAGE+":id/btSave"
                            and _exact(action.get("value"), intent["enabled"])
                            and action.get("host_bounds_ns", [10**30])[0] <= row["hostMonotonicNs"] <= intent["receipt_deadline_ns"]):
                        following = [item["event_start_index"] for item in self.data["intents"] if item["id"] > intent["id"]]
                        if following and index >= min(following):
                            continue
                        if row["commandID"] == 0x13 and _exact(model, intent["before_model"]) and _command_valid(row, 0x13, bytes(intent["target_user_bytes"])) or row["commandID"] == 0x36 and _command_valid(row, 0x36, bytes([3])):
                            matches.append(intent)
                if len(matches) != 1:
                    raise Incomplete("profile compensation refuses an unowned write or mode request")
                if row["commandID"] == 0x13:
                    model = {**deepcopy(self.original), "userBytes": deepcopy(matches[0]["target_user_bytes"])}
            elif row.get("commandID") in MUTATIONS:
                raise Incomplete("profile compensation refuses another detector mutation")
            if not _exact(row.get("modelState"), model):
                raise Incomplete("profile compensation refuses a changed nonowned model")
            sequence, when = row["commandSequence"], row["hostMonotonicNs"]
        return model

    def grade(self, intent, events=None, end=None):
        return grade_profile_save(self.runner.replay.events if events is None else events,
            intent["before_ui"], intent["action"], self.driver.observations,
            original_model=intent["before_model"], baseline_event_index=intent["baseline"]["baseline_event_index"],
            receipt_deadline_ns=intent["receipt_deadline_ns"], workflow_deadline_ns=intent["workflow_deadline_ns"],
            save_target=SAVE_TARGET, event_end_index=end if end is not None else intent["event_end_index"],
            observed_until_ns=intent["closed_ns"], association_witness=intent["association_witness"],
            association_actions=intent.get("association_actions"),
            post_association_witness=intent.get("reopened", {}).get("editor", {}).get("association_witness"),
            post_association_actions=intent.get("reopened", {}).get("editor", {}).get("association_actions"), option=self.option)

    def change(self, initial, logical, enabled, *, restoring=False, body_only=False):
        if not valid_value(self.option, enabled):
            raise Incomplete("profile Save requires a canonical selected value")
        before_model = self.current()
        before_value = logical["fields"].get(self.option.field)
        if (not _exact(before_model, initial["model"]) or not valid_value(self.option, before_value)
                or _exact(before_value, enabled)):
            raise Incomplete("profile Save lacks an independently read different canonical value")
        original_body = self.data["profile_baseline"]["body"]
        expected = self.option.target(original_body["user_bytes"], enabled)
        before_body = {key: logical["fields"][key] for key in original_body}
        known_bodies = [{**original_body, "user_bytes": intent["target_user_bytes"]}
                       for intent in self.data["intents"]
                       if owned_save_source(intent, self.driver.observations, option=self.option) is not None]
        if body_only and (not restoring or not _exact(before_model, self.original)
                          or not any(_exact(before_body, body) for body in known_bodies)
                          or _exact(before_body, original_body)):
            raise Incomplete("body-only recovery lacks its original wire and exact owned saved-body effect")
        if not body_only and not _exact(before_body, {**original_body, "user_bytes": before_model["userBytes"]}):
            raise Incomplete("profile editor differs from its original or owned logical body")
        if restoring and expected != self.original["userBytes"]:
            raise Incomplete("profile compensation may target only original full bytes")
        route = ProfileNavigation(self.driver, option=self.option)
        choice_target = {"target_value": enabled} if type(self.option) is ProfileChoiceOption else {}
        route.ensure_visible(logical["fields"], before_value, **choice_target)
        action = route.stage_option(before_value, **choice_target)
        self.navigation.save()
        staged = self.navigation.wait({"screen": "programming", self.option.field: enabled, "user_bytes": expected},
            "profile_" + self.option.key + "_staged", start_ns=action["host_bounds_ns"][1], deadline_ns=time.monotonic_ns()+15_000_000_000)
        pending = time.monotonic_ns()
        intent = {"id": len(self.data["intents"])+1, "restoring": restoring, "enabled": enabled,
            "option": self.option.record(),
            "body_only_compensation": body_only,
            "before_ui": deepcopy(logical["witness"]), "before_model": deepcopy(before_model),
            "association_witness": deepcopy(logical["association_witness"]), "baseline": deepcopy(initial["wire"]),
            "association_actions": deepcopy(logical.get("association_actions")),
            "target_user_bytes": expected, "event_start_index": len(self.runner.replay.events), "pending_ns": pending,
            "receipt_deadline_ns": pending+45_000_000_000, "workflow_deadline_ns": pending+90_000_000_000,
            "status": "intent_recorded"}
        self.data["intents"].append(intent)
        self.data["restoration"] = "required"
        self.save()
        action_count = len(self.driver.actions)
        try:
            intent["action"] = deepcopy(ProfileNavigation(self.driver, option=self.option).save(staged["fields"]))
            self.save()
            self.navigation.wait({"screen": "profiles_catalog"}, "profile_saved_catalog",
                start_ns=intent["action"]["host_bounds_ns"][1], deadline_ns=intent["workflow_deadline_ns"])
            self.navigation.leave_catalog(deadline_ns=intent["receipt_deadline_ns"])
            expected_model = {**deepcopy(self.original), "userBytes": expected}
            while time.monotonic_ns() < intent["receipt_deadline_ns"]:
                if _exact(self.current(), expected_model):
                    break
                self.runner.wait(.05)
            else:
                raise Incomplete("profile Save produced no owned actual13 within its original receipt deadline")
            reopened = self.navigation.reopened("profile_restored" if restoring else "profile_changed",
                deadline_ns=intent["workflow_deadline_ns"], expected_model=expected_model)
            intent["reopened"] = deepcopy(reopened)
            _pump(self.runner)
            intent.update(closed_ns=time.monotonic_ns(), event_end_index=len(self.runner.replay.events))
            if body_only:
                original = self.data["profile_baseline"]["body"]
                returned_body = {key: reopened["editor"]["fields"][key] for key in original}
                if (not _exact(reopened["wire"]["model"], self.original) or not _exact(returned_body, original)
                        or not _exact(self.current(), self.original)):
                    raise Incomplete("body-only recovery lacks its fresh original six-byte and editor readback")
                result = {"result": "INCOMPLETE", "reason": "cleanup-only original-body Save does not qualify the failed one-bit transaction"}
                intent.update(result=result, preservation_result={"result": "PASS", "readback": deepcopy(reopened)},
                              status="preservation_verified")
            else:
                result = self.grade(intent)
                intent.update(result=result, status="verified" if result["result"] == "PASS" else "not_verified")
            self.save()
            if not body_only:
                _require_pass(result)
            return reopened
        except BaseException as exc:
            if len(self.driver.actions) > action_count:
                intent.setdefault("action", deepcopy(self.driver.actions[action_count]))
            intent.setdefault("closed_ns", time.monotonic_ns())
            intent.setdefault("event_end_index", len(self.runner.replay.events))
            intent.setdefault("result", {"result": "FAIL" if isinstance(exc, BehaviorFailure) else "INCOMPLETE", "reason": str(exc)})
            intent["status"] = "not_verified"
            self.save()
            raise

    def restore(self):
        if self.data["restoration"] == "verified":
            return
        current = self.current()
        deadline = time.monotonic_ns()+90_000_000_000
        read = self.navigation.reopened("profile_preservation_read", deadline_ns=deadline, expected_model=current)
        fields = read["editor"]["fields"]
        original_body = self.data["profile_baseline"]["body"]
        current_body = {key: fields[key] for key in original_body}
        catalog_capture = read.get("catalog", {})
        if catalog_capture.get("fields", {}).get("screen") != "profiles_catalog":
            raise Incomplete("profile preservation lacks its fresh catalog before compensation")
        named = [row for row in catalog_capture["fields"]["catalog"] if row["name"] != GENERATED_KEY]
        if not _exact(named, self.data["profile_baseline"]["named_rows"]):
            raise Incomplete("profile preservation found a changed named catalog row before compensation")
        if not _exact(current, self.original) or not _exact(current_body, original_body):
            if any(row["restoring"] for row in self.data["intents"]):
                raise Incomplete("an original-profile Save was already attempted; no input retry is authorized")
            read = self.change(read["wire"], read["editor"], self.option.value(self.original["userBytes"]), restoring=True,
                               body_only=_exact(current, self.original))
            current, fields = self.current(), read["editor"]["fields"]
        if not _exact(current, self.original):
            raise Incomplete("profile restoration has not returned the full original detector model")
        catalog_deadline = time.monotonic_ns()+15_000_000_000
        catalog = self.navigation.catalog(deadline_ns=catalog_deadline)["fields"]["catalog"]
        result = verify_profile_return(self.data["profile_baseline"], catalog, fields)
        if self.data.get("sorter_inventory") is not None:
            final_inventory = self.navigation.inventory(self.original, deadline_ns=time.monotonic_ns()+150_000_000_000)
            self.data["sorter_return"] = verify_sorter_inventory(self.data["sorter_inventory"], final_inventory)
            self.data["sorter_return_inventory"] = final_inventory
        self.data.update(restoration="verified", restoration_result=result, restoration_readback=deepcopy(read),
                         restoration_closed_ns=time.monotonic_ns())
        self.save()
        self.navigation.leave_catalog(deadline_ns=time.monotonic_ns()+15_000_000_000)

    def seal(self, replay_hash):
        self.data["final_source_admission"] = "unverified"
        self.save()
        try:
            return self._seal(replay_hash)
        except BaseException:
            if self.data["final_source_admission"] != "verified":
                self.data["restoration"] = "unverified"
                self.save()
            raise

    def _seal(self, replay_hash):
        fixture = self.navigation.proof["fixture_source"]
        source = Path(self.runner.directory)/fixture["selected_model_path"]
        if (source.is_symlink() or hashlib.sha256(source.read_bytes()).hexdigest() != fixture["selected_model_sha256"]
                or not _exact(json.loads(source.read_text()), self.original)):
            raise Incomplete("the immutable admitted detector fixture changed")
        path = Path(self.runner.directory)/"jbv1/replay/behavior_replay_result.json"
        raw = path.read_bytes()
        if self.runner.replay is not None or hashlib.sha256(raw).hexdigest() != replay_hash:
            raise Incomplete("profile final replay is not the pinned completely drained source")
        final = json.loads(raw)
        events = final["events"]
        stops = [i for i, row in enumerate(events) if row.get("state") == "stopping"]
        if (len(stops) != 1 or events[stops[0]].get("sessionTransportActive") is not True
                or final.get("graceful_stop_confirmed") is not True or final.get("returncode") != 0
                or events[-1].get("state") != "stopped" or not _exact(self.current(events[:stops[0]]), self.original)):
            raise Incomplete("profile final source lacks its unchanged live ownership or graceful boundary")
        self.data["final_source"] = {"sha256": replay_hash, "pre_stopping_end_index": stops[0]}
        peeks = [(item.get("association_witness"), item.get("association_actions")) for item in self.data["intents"]]
        logical_reads = [item.get("reopened", {}).get("editor", {}) for item in self.data["intents"]]
        logical_reads.append(self.data.get("restoration_readback", {}).get("editor", {}))
        peeks.extend((item.get("association_witness"), item.get("association_actions")) for item in logical_reads)
        logical_sources = set()
        for witness, actions in peeks:
            if witness is None:
                continue
            first, last = witness[0], witness[-1]
            _association(witness, actions, self.driver.observations,
                identity={"session_id":first["session_id"],"boot_id":first["boot_id"],"package":PACKAGE},
                helper_hash=first["observer_apk_sha256"], after_ns=first["host_bounds_ns"][0], before_ns=last["host_bounds_ns"][1])
            revealed_sources = [row for row in self.driver.observations if row["source_id"] == witness[1]["source_id"]]
            if (len(revealed_sources) != 1 or not _exact(revealed_sources[0], witness[1])
                    or revealed_sources[0].get("label") != "profile_association_visible"):
                raise Incomplete("profile association lacks its exact owned reveal source")
            logical_sources.add(witness[1]["source_id"])
            revert_sources = [row for row in self.driver.observations if row["source_id"] == actions[1]["source_id"]]
            if len(revert_sources) != 1 or revert_sources[0].get("label") != "before_revert_profile_association_reveal":
                raise Incomplete("profile association lacks its exact owned revert source")
            logical_sources.add(revert_sources[0]["source_id"])
        for row in self.driver.observations:
            source = self.driver.directory/row["ui_xml_path"]
            raw_xml = source.read_bytes()
            if source.is_symlink() or hashlib.sha256(raw_xml).hexdigest() != row["ui_xml_sha256"]:
                raise Incomplete("profile original XML changed")
            actual = read_fields(SimpleNamespace(raw_xml=raw_xml, nodes=parse_ui(raw_xml), foreground_activity=row["foreground_activity"]),
                                 option=self.option, association_peek=row["source_id"] in logical_sources)
            if not _exact(actual, row["fields"]):
                raise Incomplete("profile derived projection changed")
        self.data["final_source_admission"] = "verified"
        self.save()
        checks = []
        for intent in self.data["intents"]:
            if intent.get("status") != "verified" or intent.get("result", {}).get("result") != "PASS":
                checks.append({"result": "INCOMPLETE", "reason": "original live profile transaction was not verified"})
                continue
            indices = [i for i, row in enumerate(events[:stops[0]]) if row.get("state") in
                       {"detector_command", "notification_requested", "notification_accepted", "notification_delayed",
                        "notification_dropped", "notification_skipped", "session_transport"}
                       and type(row.get("hostMonotonicNs")) is int and row["hostMonotonicNs"] <= intent["closed_ns"]]
            intent["sealed_end_index"] = max(indices)+1
            intent["sealed_result"] = self.grade(intent, events=events[:stops[0]], end=intent["sealed_end_index"])
            checks.append(intent["sealed_result"])
        original_value = self.option.value(self.original["userBytes"])
        expected_values = [*other_values(self.option, original_value), original_value]
        if (len(checks) != len(expected_values)
                or not _exact([row["enabled"] for row in self.data["intents"]], expected_values)
                or [row["restoring"] for row in self.data["intents"]] != [False]*(len(expected_values)-1)+[True]
                or any(row["result"] != "PASS" for row in checks)):
            self.data["qualification_evidence"] = "unverified"
            self.save()
            raise Incomplete("profile qualification requires all declared live Save epochs and unchanged final source")
        self.data["qualification_evidence"] = "verified"
        self.data["collection_completed"] = True
        self.save()
        if type(self.option) is ProfileChoiceOption:
            return [{"result": "PASS", "scope": "each finite nonoriginal choice independently saved and cold-read",
                     "option": self.option.record(), "epochs": checks[:-1]}, checks[-1]]
        return checks


def change_and_restore_option(owner, initial, logical):
    """Visit every finite nonoriginal value, then restore the observed original."""
    value = logical["fields"].get(owner.option.field)
    if not valid_value(owner.option, value) or not _exact(value, owner.option.value(initial["model"]["userBytes"])):
        raise Incomplete("selected original value is absent or contradicts the fresh six-byte baseline")
    changed = {"wire": initial, "editor": logical}
    for target in other_values(owner.option, value):
        changed = owner.change(changed["wire"], changed["editor"], target)
    return owner.change(changed["wire"], changed["editor"], value, restoring=True)


def run_profiles(runner):
    """Run through the existing programming suite lifecycle, without a camera."""
    from behavior_capture import ReplaySession, jbv1_programming_scenario
    option = select_option(getattr(runner.args, "jbv1_profile_option", LASER.key))
    scope = option_scope(option)
    checks = profile_checks(option)
    write_check = checks[1]
    if runner.journal is None:
        raise Incomplete("profile recipe requires the existing DUT recovery owner")
    saved = runner.journal.value["baseline"]
    if (saved["device"].get("proxy_ble") is not True or saved["obd"].get("enabled") is not False
            or saved["slots"].get("enabled") is not False):
        raise Incomplete("profile recipe needs saved proxy, disabled OBD and AutoPush")
    try:
        supplied = load_detector_model(runner.args.detector_model,
            expected_sha256=getattr(runner.args, "detector_model_sha256", None))
    except (ValueError, OSError) as exc:
        raise Incomplete(str(exc)) from exc
    fixture, seed = supplied["source"], supplied["model"]
    backend = getattr(runner.args, "android_observation", "observer")
    digest = getattr(runner.args, "android_observer_apk_sha256", None)
    device = AndroidDevice.select(runner.args.android_serial, adb=runner.args.adb or "adb",
        observation_backend=backend, observer_apk_sha256=digest)
    info, app = device.info(), device.package_info(PACKAGE)
    if (app.version_name, app.version_code) != SELECTED_APP_BUILD.get():
        raise Incomplete("profile adapter is not qualified for this actual package tuple")
    _prepare_awake(runner, device, info, backend=backend, observer_sha256=digest)
    device.launch(PACKAGE)
    initial = device.snapshot()
    if not _disconnected_main(initial):
        raise Incomplete("profile recipe requires the original disconnected Main")
    directory = Path(runner.directory)/"jbv1"
    directory.mkdir(mode=0o700, exist_ok=False)
    atomic_json(Path(runner.directory)/APP_RECOVERY_FILE, {"schema": 1, "identity": _identity(runner.expected),
        "package": PACKAGE, "serial": info.serial, "adb": device.adb, "version_name": app.version_name,
        "version_code": app.version_code, "boot_id": info.boot_id, "observation_backend": backend,
        "observer_apk_sha256": digest, "baseline": {"connected": False, "foreground_activity": initial.foreground_activity},
        "settings_intents": [], "app_mute_intents": [], "restoration": "required", "stage": "backed_up"})
    fixture_path = directory/"fixture-original.json"
    atomic_json(fixture_path, seed)
    fixture["selected_model_path"] = "jbv1/fixture-original.json"
    fixture["selected_model_sha256"] = hashlib.sha256(fixture_path.read_bytes()).hexdigest()
    proof = {"schema": 1, "scope": scope, "option": option.record(), "identity": _identity(runner.expected), "checks": [],
             "app_lifecycle": [], "collection_completed": False, "fixture_source": deepcopy(fixture)}
    path = directory/"profiles.json"
    driver = Jbv1Driver(device, directory/"android", session_id="profile-"+str(time.monotonic_ns()),
                        package=PACKAGE, read_fields=lambda snapshot: read_fields(snapshot, option=option))
    driver._record(initial, "original_disconnected_main")
    navigation = Navigation(runner, driver, proof, path, option=option)
    runner.plan["jbv1"] = {"proof_file": "jbv1/profiles.json", "scope": scope, "option": option.record()}
    atomic_json(Path(runner.directory)/"observations.json", runner.plan)
    owner, failure, normal, replay = None, None, None, None
    try:
        sorter_inventory = navigation.inventory(seed, deadline_ns=time.monotonic_ns()+150_000_000_000)
        catalog = sorter_inventory["catalog"]
        if sum(row["name"] == GENERATED_KEY for row in catalog) != 1:
            raise Incomplete("profile fixture needs its preexisting generated catalog entry")
        navigation.leave_catalog(deadline_ns=time.monotonic_ns()+30_000_000_000, connected=False)
        proof["catalog_before_connect"] = deepcopy(catalog)
        proof["sorter_inventory"] = sorter_inventory
        navigation.save()
        normal = runner.mode("normal")
        replay = ReplaySession(Path(runner.args.replay_executable) if getattr(runner.args, "replay_executable", None)
                               else Path(__import__('behavior_capture').__file__).resolve().parents[2]/"tools/v1replay/.build/v1replay",
            directory/"replay", "jbv1-programming", authored=jbv1_programming_scenario(), detector_volume=seed["mainVolume"])
        atomic_json(replay.out_dir/"detector-state.json", seed)
        proof["seed_sha256"] = hashlib.sha256((replay.out_dir/"detector-state.json").read_bytes()).hexdigest()
        runner.replay = replay
        replay.start()
        proof["initial_idle"] = replay.release_after_idle(3, pump=runner.pump)
        proof["source_complete"] = replay.wait_complete(timeout_s=10, pump=runner.pump)
        hidden = [row for row in replay.events if row.get("state") == "advertising_state"][-1]
        if not all(hidden.get(key) is True for key in ("hiddenAfterSubscribe", "hideAfterSubscribeConfigured", "displaySubscribed")) or hidden.get("advertising") is not False:
            raise Incomplete("profile source advertisement is not isolated before Connect")
        commands = [(i,row) for i,row in enumerate(replay.events) if row.get("state") == "detector_command"]
        if not commands or not _exact(_latest_model(replay.events), seed):
            raise Incomplete("actual pre-Connect model differs from the independently saved original fixture")
        proof.update(hidden_upstream=hidden, upstream_anchor_index=commands[-1][0],
            upstream_anchor=deepcopy(commands[-1][1]), detector_before_phone=deepcopy(seed))
        deadline = time.monotonic_ns()+90_000_000_000
        index = navigation.connect("profile_initial", deadline_ns=deadline)
        initial_read = navigation.baseline("profile_original_wire", after_event_index=index, deadline_ns=deadline, expected_model=seed)
        initial_editor = navigation.editor(deadline_ns=deadline)
        logical = navigation.association(initial_editor, deadline_ns=deadline)
        binding = {"identity": _identity(runner.expected), "serial": info.serial, "boot_id": info.boot_id,
                   "package": PACKAGE, "version_name": app.version_name, "version_code": app.version_code,
                   "observer_apk_sha256": initial_read["witness"]["observer_apk_sha256"]}
        owner = Owner(runner, navigation, initial_read, catalog, logical, binding, option=option)
        owner.current()
        proof["checks"].append({"check": SNAPSHOT_CHECK, "result": "PASS", "scope": scope,
                                 "baseline": deepcopy(initial_read), "profile_editor": deepcopy(logical)})
        change_and_restore_option(owner, initial_read, logical)
        owner.restore()
        proof["collection_completed"] = True
    except BaseException as exc:  # noqa: BLE001 - independent preservation must run on interruption
        failure = exc
        proof.update(error=type(exc).__name__, reason=str(exc), collection_completed=False)
    finally:
        if owner is not None:
            try:
                owner.restore()
            except BaseException as exc:  # noqa: BLE001 - independent preservation must run on interruption
                failure = failure or exc
                proof.update(restoration_error=str(exc), collection_completed=False)
        if replay is not None:
            try:
                final = replay.finish(proof["collection_completed"])
                digest = hashlib.sha256((directory/"replay/behavior_replay_result.json").read_bytes()).hexdigest()
                proof["replay_sha256"] = digest
                if final.get("graceful_stop_confirmed") is True:
                    runner.replay = None
                if (owner is None or owner.data["restoration"] != "verified" or final.get("lifecycle_completed") is not True
                        or not _exact(json.loads((directory/"replay/detector-state.json").read_text()), seed)):
                    raise Incomplete("profile source lifecycle or flushed original fixture remains unverified")
                proof["checks"].append({"check": LIFECYCLE_CHECK, "result": "PASS", "scope": "finite clear source; graceful original modeled fixture flushed"})
                sealed = owner.seal(digest)
                proof["checks"].extend([
                    {**sealed[0], "check": write_check}, {**sealed[1], "check": RESTORATION_CHECK}])
            except BaseException as exc:  # noqa: BLE001 - independent preservation must run on interruption
                failure = failure or exc
                proof.update(final_evidence_error=str(exc), collection_completed=False)
                if owner is not None and owner.data.get("final_source_admission") != "verified":
                    owner.data["restoration"] = "unverified"
                    owner.save()
        if normal is not None:
            try:
                status = runner.status()
                if any(status.get(key) != normal.get(key) for key in ("git", "image", "boot", "mode", "slot", "persist", "enabled")):
                    raise Incomplete("DUT configuration changed before replay target admission")
                runner.observe_replay_target()
            except BaseException as exc:  # noqa: BLE001 - independent preservation must run on interruption
                failure = failure or exc
                proof.update(target_admission_error=str(exc), collection_completed=False)
        for check in checks[:-1]:
            if not any(row.get("check") == check for row in proof["checks"]):
                proof["checks"].append({"check": check, "result": "FAIL" if isinstance(failure, BehaviorFailure) else "INCOMPLETE",
                                         "reason": str(failure) if failure else "required profile evidence absent"})
        navigation.save()
        runner.checks.extend(proof["checks"])
    if failure is not None:
        raise failure
    if not proof["collection_completed"]:
        raise Incomplete("profile collection or restoration is incomplete")
    return []
