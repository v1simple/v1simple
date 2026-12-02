"""Preserving detector programming through the real JBV1 app and BLE proxy.

Detector bytes belong to the existing live replay owner. The main-screen
summary is independent app evidence; popup text alone does not report a bit.
"""
from __future__ import annotations

from copy import deepcopy
import hashlib
import json
from pathlib import Path
import time
from types import SimpleNamespace

from android import AndroidDevice, parse_ui
from behavior_state import BehaviorFailure, Incomplete, atomic_json
from jbv1 import (Jbv1Driver, PACKAGE, RECOVERY_FILE as APP_RECOVERY_FILE, SUPPORTED_VERSION,
                  _bounds, _disconnected_main, _identity, _prepare_awake, _pump, _require_pass,
                  _same, _selector, _wait_app, read_v1_fields)
from jbv1_controls import _command_valid
from jbv1_programming_contract import (MUTATIONS, find_user_bytes_baseline,
                                       grade_user_bytes_programming, user_bytes_target)


RECOVERY_FILE = "jbv1-programming-recovery.json"
SNAPSHOT_CHECK = "jbv1_programming_snapshot"
CHECK = "jbv1_programming_write"
RESTORATION_CHECK = "jbv1_programming_restoration"
LIFECYCLE_CHECK = "jbv1_programming_lifecycle"
CHECKS = (SNAPSHOT_CHECK, CHECK, RESTORATION_CHECK, LIFECYCLE_CHECK, "jbv1_android_restoration")
OWNED_BIT = (0, 0)
QUICK_CONTROLS = (("tvX", "X"), ("tvK", "K"), ("tvLaser", "LASER"), ("tvClose", "CLOSE"))
SCOPE = "one X-band programming bit; six-byte readback and reopened app UI; no physical detector or full app-database backup"


def _quick_selector(resource="tvX", text="X"):
    return _selector(resource, text=text, class_name="android.widget.TextView", enabled=True, clickable=True)


def _selector_dict(selector):
    return {key: value for key, value in vars(selector).items() if value is not None}


def read_programming_fields(snapshot):
    """Read the actual X summary, never the quick-change button's fixed text."""
    nodes = parse_ui(snapshot.raw_xml)
    actual = SimpleNamespace(**{**vars(snapshot), "nodes": nodes})
    fields = read_v1_fields(actual)
    fields.update(x_enabled=None, x_programming_text=None, programming_profile_label=None)
    fields["quick_change_visible"] = all(
        len([node for node in nodes if _quick_selector(resource, text).matches(node) and 16 in node.action_ids]) == 1
        for resource, text in QUICK_CONTROLS)
    if (snapshot.foreground_activity != PACKAGE + "/.V1Screen"
            or fields.get("connected") is not True or fields.get("screen") != "v1"):
        return fields
    profiles = [node for node in nodes if node.package == PACKAGE and node.visible
                and node.resource_id == PACKAGE + ":id/tvProfileSweeps"]
    if len(profiles) == 1:
        fields["programming_profile_label"] = profiles[0].text
    matches = [node for node in nodes if node.package == PACKAGE and node.visible
               and node.resource_id == PACKAGE + ":id/tvXEnabled"]
    if len(matches) != 1:
        return fields
    text = matches[0].text
    fields["x_programming_text"] = text
    if text in ("XF", "XO", "XR"):
        fields["x_enabled"] = True
    elif text == "X":
        fields["x_enabled"] = False
    return fields


def _latest_model(events):
    commands = [row for row in events if row.get("state") == "detector_command"]
    if not commands:
        raise Incomplete("programming has no actual detector model callback")
    model = commands[-1].get("modelState")
    try:
        user_bytes_target(model, owned_bit=OWNED_BIT, enabled=True)
    except (TypeError, ValueError, KeyError) as exc:
        raise Incomplete("programming has no complete supported detector model") from exc
    return deepcopy(model)


class _Navigation:
    def __init__(self, runner, driver, proof, path):
        self.runner, self.driver, self.device = runner, driver, driver.device
        self.proof, self.path = proof, path

    def save(self):
        self.proof.update(android_observations=deepcopy(self.driver.observations),
                          android_actions=deepcopy(self.driver.actions),
                          android_observation_errors=deepcopy(self.driver.observation_errors))
        atomic_json(self.path, self.proof)

    def wait(self, expected, label, *, start_ns, deadline_ns):
        result = _wait_app(self.runner, self.driver, expected, start_ns=start_ns,
                           deadline_ns=deadline_ns, label=label)
        self.save()
        _require_pass(result)
        return result["witness"]

    def connect(self, label, *, deadline_ns):
        index = len(self.runner.replay.events)
        action = self.driver.semantic_click(label + "_connect", _selector("btConnect", text="Connect", clickable=True))
        self.save()
        self.wait({"connected": True, "screen": "v1"}, label + "_connected",
                  start_ns=action["host_bounds_ns"][1], deadline_ns=deadline_ns)
        return index

    def baseline(self, label, *, after_event_index, deadline_ns, expected_model=None):
        def judge(*, deadline_ns, observed_until_ns=None):
            observed = self.driver.observations[-1]
            fields = observed.get("fields", {})
            try:
                model = _latest_model(self.runner.replay.events)
                if expected_model is not None and not _same(model, expected_model):
                    raise Incomplete("programming readback model does not yet match its owned target")
                wire = find_user_bytes_baseline(self.runner.replay.events, model,
                    before_ns=observed["host_bounds_ns"][0], after_event_index=after_event_index)
                if (fields.get("screen") != "v1" or fields.get("connected") is not True
                        or fields.get("device_generation") != "GN2" or fields.get("programming_profile_label") != "Unknown"
                        or type(fields.get("x_enabled")) is not bool
                        or fields["x_enabled"] is not bool(model["userBytes"][0] & 1)):
                    raise Incomplete("programming lacks fresh original/owned main-screen and generated-profile evidence")
            except Incomplete as exc:
                return {"result": "INCOMPLETE", "reason": str(exc)}
            return {"result": "PASS", "witness": observed, "model": model, "wire": wire}
        result = _wait_app(self.runner, self.driver, None, start_ns=time.monotonic_ns(),
                           deadline_ns=deadline_ns, label=label, judge=judge)
        self.save()
        _require_pass(result)
        return result

    def reconnect(self, label, *, deadline_ns, expected_model=None):
        if time.monotonic_ns() >= deadline_ns:
            raise Incomplete("programming cold-read deadline expired before navigation")
        before = self.device.process_state(PACKAGE)
        lifecycle = {"label": label, "host_start_ns": time.monotonic_ns(), "before": before}
        self.proof["app_lifecycle"].append(lifecycle)
        self.save()
        self.device.force_stop(PACKAGE)
        stopped = self.device.process_state(PACKAGE)
        lifecycle["stopped"] = stopped
        self.save()
        if stopped.get("pid") is not None or stopped.get("returncode") != 1:
            raise Incomplete("programming reread did not stop the original app process")
        if time.monotonic_ns() >= deadline_ns:
            raise Incomplete("programming cold-read deadline expired before launch")
        self.device.launch(PACKAGE)
        launched = self.device.process_state(PACKAGE)
        lifecycle.update(launched=launched, host_end_ns=time.monotonic_ns())
        self.save()
        if (launched.get("pid") is None or launched.get("returncode") != 0
                or before.get("pid") is not None and before["pid"] == launched["pid"]
                or any(row.get("boot_id") != self.driver.boot_id for row in (before, stopped, launched))):
            raise Incomplete("programming reread did not establish a fresh same-boot app process")
        self.wait({"screen": "main", "connected": False}, label + "_main",
                  start_ns=lifecycle["host_start_ns"], deadline_ns=deadline_ns)
        index = self.connect(label, deadline_ns=deadline_ns)
        result = self.baseline(label + "_fresh_bytes", after_event_index=index,
                               deadline_ns=deadline_ns, expected_model=expected_model)
        lifecycle.update(readback_source_id=result["witness"]["source_id"],
                         query_index=result["wire"]["baseline_event_index"], complete=True)
        self.save()
        return result

    def open_quick(self, before, *, deadline_ns):
        fields = before["fields"]
        context = tuple(_selector(resource, text=text) for resource, text in (
            ("tvJBV1info", fields["app_info"]), ("tvV1C", "GN2"),
            ("tvXEnabled", fields["x_programming_text"]), ("tvProfileSweeps", "Unknown")))
        action = self.driver.area_long_press("open_programming_quick_change", _selector(
            "llSettings", class_name="android.widget.LinearLayout"), context=context)
        self.save()
        receipt = action.get("control_receipt") or {}
        if (action.get("input_method") != "adb_area_long_press" or receipt.get("command_completed") is not True
                or receipt.get("transport_outcome") != "command_completed"):
            raise Incomplete("programming popup navigation has no completed once-only area hold")
        return self.wait({"quick_change_visible": True}, "programming_quick_change",
                         start_ns=action["host_bounds_ns"][1], deadline_ns=deadline_ns)


class _Owner:
    def __init__(self, runner, navigation, initial, binding):
        self.runner, self.navigation, self.driver = runner, navigation, navigation.driver
        self.proof = navigation.proof
        self.path = Path(runner.directory) / RECOVERY_FILE
        if self.path.exists():
            raise Incomplete("detector programming ownership already exists")
        self.original = deepcopy(initial["model"])
        self.data = {"schema": 1, "scope": SCOPE, "binding": deepcopy(binding),
                     "original_model": self.original, "baseline": deepcopy(initial),
                     "anchor_index": initial["wire"]["baseline_event_index"],
                     "generation": initial["wire"]["transport_generation"], "intents": [],
                     "restoration": "required", "collection_completed": False}
        self.save()

    def save(self):
        self.data.update(observations=deepcopy(self.driver.observations), actions=deepcopy(self.driver.actions))
        atomic_json(self.path, self.data)
        self.proof["programming"] = deepcopy(self.data)
        self.navigation.save()

    def _owns_write(self, command):
        for intent in self.data["intents"]:
            action = intent.get("action", {})
            receipt = action.get("control_receipt") or {}
            if (_bounds(action.get("host_bounds_ns")) and action.get("input_method") == "semantic_click"
                    and receipt.get("action_attempted") in (True, "true")
                    and action.get("target", {}).get("resource_id") == PACKAGE + ":id/tvX"
                    and action.get("value") is intent["enabled"]
                    and command["hostMonotonicNs"] >= max(intent["pending_ns"], action["host_bounds_ns"][0])
                    and _command_valid(command, 0x13, bytes(intent["target_user_bytes"]))):
                return intent
        return None

    def current(self):
        _pump(self.runner)
        events = self.runner.replay.events
        index = self.proof.get("upstream_anchor_index", self.data["anchor_index"])
        anchor = events[index]
        model = deepcopy(self.original)
        sequence, when = anchor["commandSequence"], anchor["hostMonotonicNs"]
        for row in events[index + 1:]:
            if row.get("state") == "session_transport" and row.get("active") is not True:
                raise Incomplete("programming upstream owner retired during the owned transaction")
            if row.get("state") != "detector_command":
                continue
            if (type(row.get("transportGeneration")) is not int or row["transportGeneration"] != self.data["generation"]
                    or type(row.get("commandSequence")) is not int or row["commandSequence"] != sequence + 1
                    or type(row.get("hostMonotonicNs")) is not int or row["hostMonotonicNs"] < when):
                raise Incomplete("programming callback stream lost its actual order or generation")
            if row.get("commandID") == 0x13 and row.get("accepted") is True:
                intent = self._owns_write(row)
                if intent is None:
                    raise Incomplete("programming recovery refuses an unowned user-byte write")
                model = {**deepcopy(self.original), "userBytes": deepcopy(intent["target_user_bytes"])}
            elif row.get("commandID") in MUTATIONS:
                raise Incomplete("programming recovery refuses another detector mutation")
            if not _same(row.get("modelState"), model):
                raise Incomplete("programming recovery refuses changed nonowned detector state")
            sequence, when = row["commandSequence"], row["hostMonotonicNs"]
        return model

    def grade(self, intent, *, closed_ns=None, event_end_index=None):
        return grade_user_bytes_programming(self.runner.replay.events, intent["before_ui"], intent["action"],
            self.driver.observations, original_model=intent["before_model"], expected_user_bytes=intent["target_user_bytes"],
            owned_bit=OWNED_BIT, baseline_event_index=intent["baseline"]["baseline_event_index"],
            deadline_ns=intent["response_deadline_ns"], save_target=intent["save_target"], save_route="immediate_toggle",
            event_end_index=event_end_index, observed_until_ns=closed_ns)

    def wait_write(self, intent):
        """Let an asynchronous app write arrive before stopping its process."""
        expected = {**deepcopy(intent["before_model"]), "userBytes": intent["target_user_bytes"]}
        deadline = intent["response_deadline_ns"]
        while time.monotonic_ns() < deadline:
            _pump(self.runner)
            writes = [row for row in self.runner.replay.events[intent["event_start_index"]:]
                      if row.get("state") == "detector_command" and row.get("commandID") == 0x13]
            if any(not _command_valid(row, 0x13, bytes(intent["target_user_bytes"])) for row in writes):
                raise BehaviorFailure("programming input produced a rejected or different actual user-byte write")
            current = self.current()
            matches = [row for row in writes if type(row.get("hostMonotonicNs")) is int
                       and intent["action"]["host_bounds_ns"][0] <= row["hostMonotonicNs"] <= deadline]
            if matches and _same(current, expected):
                intent["write_delivery"] = {"result": "PASS", "actual_callbacks": deepcopy(matches),
                                             "observed_ns": time.monotonic_ns(), "deadline_ns": deadline}
                self.save()
                return
            self.runner.wait(.05)
        intent["write_delivery"] = {"result": "INCOMPLETE", "deadline_ns": deadline,
                                     "reason": "no owned actual user-byte write before the original response deadline"}
        self.save()
        raise Incomplete(intent["write_delivery"]["reason"])

    def change(self, baseline, enabled, *, restoring=False):
        model, before = baseline["model"], baseline["witness"]
        if (not _same(self.current(), model) or before["fields"].get("programming_profile_label") != "Unknown"
                or before["fields"].get("x_enabled") is not (not enabled)):
            raise Incomplete("programming input lacks the fresh original or owned opposite state")
        deadline = time.monotonic_ns() + 45_000_000_000
        self.navigation.open_quick(before, deadline_ns=deadline)
        self.current()
        target = user_bytes_target(model, owned_bit=OWNED_BIT, enabled=enabled)
        intent = {"id": len(self.data["intents"]) + 1, "restoring": restoring, "enabled": enabled,
                  "before_ui": deepcopy(before), "before_model": deepcopy(model), "baseline": deepcopy(baseline["wire"]),
                  "target_user_bytes": target, "pending_ns": time.monotonic_ns(),
                  "event_start_index": len(self.runner.replay.events), "status": "intent_recorded",
                  "save_target": _selector_dict(_quick_selector())}
        self.data["intents"].append(intent)
        self.save()
        action_count = len(self.driver.actions)
        try:
            action = self.driver.semantic_click("restore_x_programming" if restoring else "change_x_programming",
                                                _quick_selector(), value=enabled)
            intent["action"] = deepcopy(action)
            intent["response_deadline_ns"] = action["host_bounds_ns"][1] + 45_000_000_000
            self.save()
            self.wait_write(intent)
            expected = {**deepcopy(model), "userBytes": target}
            reopened = self.navigation.reconnect("programming_restore" if restoring else "programming_changed",
                deadline_ns=intent["response_deadline_ns"], expected_model=expected)
            intent["reopened"] = deepcopy(reopened)
            _pump(self.runner)
            intent.update(closed_ns=time.monotonic_ns(), event_end_index=len(self.runner.replay.events))
            result = self.grade(intent, closed_ns=intent["closed_ns"], event_end_index=intent["event_end_index"])
            intent.update(result=result, status="verified" if result["result"] == "PASS" else "not_verified")
            self.save()
            _require_pass(result)
            return result
        except BaseException as exc:
            if len(self.driver.actions) > action_count:
                intent.setdefault("action", deepcopy(self.driver.actions[action_count]))
            intent.setdefault("closed_ns", time.monotonic_ns())
            intent.setdefault("event_end_index", len(self.runner.replay.events))
            intent.update(error=type(exc).__name__, status="not_verified")
            self.save()
            raise

    def restore(self):
        if self.data["restoration"] == "verified":
            return self.data["restoration_result"]
        try:
            model = self.current()
            fresh = self.navigation.reconnect("programming_cleanup_read", deadline_ns=time.monotonic_ns() + 60_000_000_000,
                                              expected_model=model)
            if not _same(model, self.original):
                self.change(fresh, bool(self.original["userBytes"][0] & 1), restoring=True)
                fresh = self.data["intents"][-1]["reopened"]
            if (not _same(self.current(), self.original) or not _same(fresh["model"], self.original)
                    or fresh["witness"]["fields"].get("programming_profile_label") != "Unknown"):
                raise Incomplete("original programming bytes and generated profile remain unverified")
            self.data.update(restoration="verified", restored=fresh, restoration_event_end_index=len(self.runner.replay.events))
            result = {"check": RESTORATION_CHECK, "result": "PASS", "evidence": RECOVERY_FILE,
                      "scope": "all six original bytes, full unchanged detector model, fresh query and reopened app summary"}
            self.data["restoration_result"] = result
            self.save()
            return result
        except BaseException as exc:
            self.data.update(restoration="unverified", restoration_error=type(exc).__name__)
            self.save()
            raise


def restore_programming(runner):
    """Restore only the still-live owner; crash resumption is not inferred."""
    path = Path(runner.directory) / RECOVERY_FILE
    if not path.exists():
        return "not_needed"
    owner = getattr(runner, "_jbv1_programming_owner", None)
    if owner is None or runner.replay is None:
        raise Incomplete("detector programming requires its still-live admitted recovery owner")
    owner.restore()
    return owner.data["restoration"]


def run_programming(runner):
    """Use the shared DUT, replay and Android owners for one preserving write."""
    from behavior_capture import ReplaySession, jbv1_programming_scenario

    if runner.journal is None:
        raise Incomplete("JBV1 programming requires the admitted DUT recovery owner")
    baseline = runner.journal.value["baseline"]
    if (baseline["device"].get("proxy_ble") is not True or baseline["obd"].get("enabled") is not False
            or baseline["slots"].get("enabled") is not False):
        raise Incomplete("programming requires saved BLE proxy, disabled OBD and disabled AutoPush")
    backend = getattr(runner.args, "android_observation", "observer")
    digest = getattr(runner.args, "android_observer_apk_sha256", None)
    device = AndroidDevice.select(runner.args.android_serial, adb=runner.args.adb or "adb",
                                  observation_backend=backend, observer_apk_sha256=digest)
    info, app = device.info(), device.package_info(PACKAGE)
    if app.version_name != SUPPORTED_VERSION:
        raise Incomplete("programming adapter is not verified for this app version")
    _prepare_awake(runner, device, info, backend=backend, observer_sha256=digest)
    device.launch(PACKAGE)
    initial = device.snapshot()
    if not _disconnected_main(initial):
        raise Incomplete("programming requires the original disconnected Main screen")
    directory = Path(runner.directory) / "jbv1"
    directory.mkdir(mode=0o700, exist_ok=False)
    app_path = Path(runner.directory) / APP_RECOVERY_FILE
    atomic_json(app_path, {"schema": 1, "identity": _identity(runner.expected), "package": PACKAGE,
        "serial": info.serial, "adb": device.adb, "version_name": app.version_name, "version_code": app.version_code,
        "boot_id": info.boot_id, "observation_backend": backend, "observer_apk_sha256": digest,
        "baseline": {"connected": False, "foreground_activity": initial.foreground_activity},
        "settings_intents": [], "app_mute_intents": [], "restoration": "required", "stage": "backed_up"})
    proof = {"schema": 1, "scope": SCOPE, "identity": _identity(runner.expected), "checks": [],
             "app_lifecycle": [], "collection_completed": False}
    path = directory / "programming.json"
    driver = Jbv1Driver(device, directory / "android", session_id="programming-" + str(time.monotonic_ns()),
                        package=PACKAGE, read_fields=read_programming_fields)
    driver._record(initial, "original_disconnected_main")
    navigation = _Navigation(runner, driver, proof, path)
    navigation.save()
    runner.plan["jbv1"] = {"proof_file": "jbv1/programming.json", "scope": SCOPE}
    atomic_json(Path(runner.directory) / "observations.json", runner.plan)
    owner, failure, normal = None, None, None
    try:
        normal = runner.mode("normal")
        proof["normal_before"] = normal
        replay = ReplaySession(Path(__file__).resolve().parents[2] / "tools/v1replay/.build/v1replay",
                               directory / "replay", "jbv1-programming", authored=jbv1_programming_scenario())
        runner.replay = replay
        replay.start()
        proof["initial_idle"] = replay.release_after_idle(3, pump=runner.pump)
        proof["source_complete"] = replay.wait_complete(timeout_s=10, pump=runner.pump)
        advertisements = [row for row in replay.events if row.get("state") == "advertising_state"]
        hidden = advertisements[-1] if advertisements else {}
        if not (hidden.get("hiddenAfterSubscribe") is True and hidden.get("hideAfterSubscribeConfigured") is True
                and hidden.get("displaySubscribed") is True and hidden.get("advertising") is False):
            raise Incomplete("programming upstream advertisement was not isolated before phone connection")
        proof["hidden_upstream"] = hidden
        commands = [(index, row) for index, row in enumerate(replay.events) if row.get("state") == "detector_command"]
        if (not commands or type(commands[-1][1].get("transportGeneration")) is not int
                or commands[-1][1]["transportGeneration"] < 0):
            raise Incomplete("programming has no initial upstream generation before phone connection")
        proof.update(upstream_anchor_index=commands[-1][0], upstream_anchor=deepcopy(commands[-1][1]),
                     upstream_generation=commands[-1][1]["transportGeneration"],
                     detector_before_phone=_latest_model(replay.events))
        navigation.save()
        deadline = time.monotonic_ns() + 60_000_000_000
        index = navigation.connect("programming_initial", deadline_ns=deadline)
        original = navigation.baseline("programming_original", after_event_index=index, deadline_ns=deadline,
                                       expected_model=proof["detector_before_phone"])
        if (original["wire"]["transport_generation"] != proof["upstream_generation"]
                or any(row.get("state") == "session_transport" and row.get("active") is not True
                       for row in replay.events[proof["upstream_anchor_index"] + 1:])):
            raise Incomplete("programming lost the original upstream owner during phone admission")
        binding = {"identity": _identity(runner.expected), "serial": info.serial, "boot_id": info.boot_id,
                   "package": PACKAGE, "version_name": app.version_name, "version_code": app.version_code,
                   "observer_apk_sha256": original["witness"]["observer_apk_sha256"]}
        owner = _Owner(runner, navigation, original, binding)
        runner._jbv1_programming_owner = owner
        proof["checks"].append({"check": SNAPSHOT_CHECK, "result": "PASS", "evidence": RECOVERY_FILE,
                                "baseline": original, "scope": "actual six-byte query, complete model and original app summary"})
        result = owner.change(original, not bool(owner.original["userBytes"][0] & 1))
        proof["checks"].append({**result, "check": CHECK})
        owner.data["collection_completed"] = True
        owner.save()
        proof["collection_completed"] = True
    except BaseException as exc:
        failure = exc
        proof["error"] = type(exc).__name__
        if not any(row.get("check") == CHECK for row in proof["checks"]):
            proof["checks"].append({"check": CHECK, "result": "FAIL" if isinstance(exc, BehaviorFailure) else "INCOMPLETE",
                                    "reason": str(exc)})
    finally:
        if owner is not None:
            try:
                proof["checks"].append(owner.restore())
            except BaseException as exc:
                proof["checks"].append({"check": RESTORATION_CHECK, "result": "FAIL" if isinstance(exc, BehaviorFailure) else "INCOMPLETE",
                                        "reason": str(exc)})
                proof["collection_completed"] = False
                failure = failure or exc
            try:
                for intent in owner.data["intents"]:
                    if intent.get("status") == "verified":
                        result = owner.grade(intent, closed_ns=intent["closed_ns"], event_end_index=intent["event_end_index"])
                        if result["result"] != "PASS":
                            proof["checks"][:] = [row for row in proof["checks"] if row.get("check") != CHECK]
                            proof["checks"].append({**result, "check": CHECK})
                            _require_pass(result)
            except BaseException as exc:
                proof["collection_completed"] = False
                failure = failure or exc
        replay = runner.replay
        if replay is not None:
            try:
                result = replay.finish(proof["collection_completed"])
                proof["replay_sha256"] = hashlib.sha256((directory / "replay" / "behavior_replay_result.json").read_bytes()).hexdigest()
                if result.get("graceful_stop_confirmed") is True:
                    runner.replay = None
                disk = json.loads((directory / "replay" / "detector-state.json").read_text())
                if (owner is None or owner.data["restoration"] != "verified" or not _same(disk, owner.original)
                        or result.get("lifecycle_completed") is not True):
                    raise Incomplete("programming source lifecycle or flushed original detector state remains unverified")
                proof["checks"].append({"check": LIFECYCLE_CHECK, "result": "PASS", "scope": "finite authored clear completed; graceful stop flushed original modeled detector state",
                                        "state_sha256": hashlib.sha256((directory / "replay" / "detector-state.json").read_bytes()).hexdigest()})
            except BaseException as exc:
                proof["checks"].append({"check": LIFECYCLE_CHECK, "result": "INCOMPLETE", "reason": str(exc)})
                proof["collection_completed"] = False
                failure = failure or exc
        if normal is not None:
            try:
                current = runner.status()
                if any(current.get(key) != normal.get(key) for key in ("git", "image", "boot", "mode", "slot", "persist", "enabled")):
                    raise Incomplete("programming DUT identity or configuration changed before target admission")
                runner.observe_replay_target()
            except BaseException as exc:
                proof["target_observation_error"] = type(exc).__name__
                proof["collection_completed"] = False
                failure = failure or exc
        navigation.save()
        runner.checks.extend(proof["checks"])
    if failure is not None:
        raise failure
    if not proof["collection_completed"]:
        raise Incomplete("detector programming collection or restoration is incomplete")
    return []
