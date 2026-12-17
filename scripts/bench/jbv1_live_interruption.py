"""One live-warning process interruption through the existing preserving Runner."""
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import time
from types import SimpleNamespace

from android import AndroidDevice, parse_ui
from behavior_capture import ReplaySession, RecordedFrames, jbv1_scenario
from behavior_state import BehaviorFailure, Incomplete, atomic_json
from behavior_visual import _visible
import jbv1 as j
from jbv1_background import source_history

PACKAGE = j.PACKAGE
OWNER = "jbv1-live-interruption-recovery.json"
STARTUP = "jbv1-live-interruption-startup.json"
PROOF = "jbv1/live-interruption.json"
CHECK = "jbv1_live_interruption_fresh_warning"
PHYSICAL = "jbv1_live_interruption_dut_warning"
SOURCE = "jbv1_live_interruption_source"
CHECKS = {CHECK, PHYSICAL, SOURCE, "jbv1_android_restoration"}


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def stopped(row, boot):
    return (row.get("boot_id") == boot and row.get("pid") is None
            and type(row.get("returncode")) is int and row["returncode"] == 1
            and row.get("stdout", "").strip() == "" and row.get("stderr", "") == "")


def running(row, boot, *, different_from=None):
    return (row.get("boot_id") == boot and type(row.get("pid")) is int and row["pid"] > 0
            and row["pid"] != different_from and type(row.get("returncode")) is int
            and row["returncode"] == 0 and row.get("stdout", "").strip() == str(row["pid"])
            and row.get("stderr", "") == "")


def startup_launch(runner, device, info, directory, *, startup_file=STARTUP):
    """Own the startup process before any launch, including a lost reply."""
    path = Path(runner.directory) / startup_file
    if path.exists():
        raise Incomplete("startup launch already has an owner; no launch repeated")
    before = device.process_state(PACKAGE)
    if not (running(before, info.boot_id) or stopped(before, info.boot_id)):
        raise Incomplete("startup has no canonical same-boot initial process state")
    record = {"schema": 1, "identity": j._identity(runner.expected), "serial": info.serial,
        "adb": device.adb, "boot_id": info.boot_id,
        "observer_apk_sha256": runner.args.android_observer_apk_sha256,
        "before_process": before, "launch_attempts": 1,
        "request_before_ns": time.monotonic_ns(), "transport_outcome": "uncertain",
        "state": "launch_intent", "restoration": "required"}
    atomic_json(path, record)
    try:
        device.launch(PACKAGE)
        record["transport_outcome"] = "command_completed"
    except Exception as exc:
        record["launch_error"] = type(exc).__name__ + ": " + str(exc)
    finally:
        record["request_after_ns"] = time.monotonic_ns()
        atomic_json(path, record)
    try:
        initial = j.wait_for_main(device, info.boot_id, runner.directory)
        raw_path = directory / "startup-observed.xml"
        raw_path.write_text(initial.raw_xml)
        record["observed"] = {"xml_path": str(raw_path.relative_to(runner.directory)),
            "sha256": sha(raw_path), "foreground_activity": initial.foreground_activity,
            "boot_id": initial.boot_id, "host_bounds_ns": [initial.host_start_ns, initial.host_end_ns]}
        process = device.process_state(PACKAGE)
        record["after_process"] = process
        atomic_json(path, record)
        if (initial.boot_id != info.boot_id or not j._disconnected_main(initial)
                or not running(process, info.boot_id)
                or process["host_start_ns"] < initial.host_end_ns
                or initial.host_start_ns < record["request_after_ns"]
                or running(before, info.boot_id) and process["pid"] != before["pid"]):
            raise Incomplete("startup launch lacks a fresh same-boot Main and admitted process")
        record.update(state="Main_and_process_verified", pid=process["pid"])
        atomic_json(path, record)
        return initial, process
    except BaseException as exc:
        record.update(state="unverified", read_error=type(exc).__name__ + ": " + str(exc))
        atomic_json(path, record)
        raise


class Interruption:
    def __init__(self, runner, driver, proof, original):
        self.runner, self.driver, self.device, self.proof = runner, driver, driver.device, proof
        self.original = deepcopy(original)
        self.path = Path(runner.directory) / OWNER
        if self.path.exists():
            raise Incomplete("interruption ownership already exists; no input repeated")
        self.data = {"schema": 1, "identity": j._identity(runner.expected),
            "session_id": driver.session_id, "boot_id": driver.boot_id,
            "serial": runner.args.android_serial, "adb": runner.args.adb,
            "observer_apk_sha256": runner.args.android_observer_apk_sha256,
            "original_model": deepcopy(original), "process_reads": [], "inputs": [],
            "original_pid": proof["original_process"]["pid"],
            "restoration": "required", "source_started": False, "collection_completed": False}
        self.save()

    def save(self):
        atomic_json(self.path, self.data)
        atomic_json(Path(self.runner.directory) / PROOF, self.proof)

    def source(self):
        j._pump(self.runner)
        return source_history(self.runner.replay.events, self.original)

    def process(self, label, *, absent=False, different_from=None):
        row = {"label": label, **self.device.process_state(PACKAGE)}
        self.data["process_reads"].append(row)
        self.save()
        if not j._bounds([row.get("host_start_ns"), row.get("host_end_ns")]):
            raise Incomplete("interruption process observation has no actual bounds")
        if not (stopped(row, self.driver.boot_id) if absent
                else running(row, self.driver.boot_id, different_from=different_from)):
            raise Incomplete("interruption process/boot read does not match its owned stage")
        self.source()
        return row

    def lifecycle_once(self, kind):
        if kind not in {"stop_live", "launch_after_new_warning"}:
            raise ValueError("unsupported process input")
        if any(row["kind"] == kind for row in self.data["inputs"]):
            raise Incomplete("process input already attempted; uncertain input is never repeated")
        record = {"kind": kind, "attempts": 1, "request_before_ns": time.monotonic_ns(),
            "event_count": len(self.runner.replay.events), "transport_outcome": "uncertain",
            "scope": "ADB command completion only; independent process/UI reads establish outcome"}
        self.data["inputs"].append(record)
        self.save()
        try:
            (self.device.force_stop if kind == "stop_live" else self.device.launch)(PACKAGE)
            record["transport_outcome"] = "command_completed"
        except Exception as exc:
            record["error"] = type(exc).__name__ + ": " + str(exc)
        finally:
            record["request_after_ns"] = time.monotonic_ns()
            self.save()
        return record

    def kill_live(self):
        before = self.driver.observe("immediately_before_live_stop")
        if any(before["fields"].get(k) != v for k, v in
               {"screen": "v1", "connected": True, "has_alert": True,
                "frequency": "34.700", "band": "ka", "counter": "1"}.items()):
            raise Incomplete("live stop lacks its fresh original warning")
        process = self.process("before_live_stop")
        if process["pid"] != self.data["original_pid"]:
            raise Incomplete("initial app process changed before the one live kill")
        self.data["before_stop_ui"] = before
        self.save()
        action = self.lifecycle_once("stop_live")
        absent = self.process("after_live_stop", absent=True)
        self.data["stop_verified"] = True
        self.proof["stopped_warning_start_ns"] = absent["host_end_ns"]
        self.runner.wait(1.2)
        end = self.process("after_stopped_warning", absent=True)
        self.proof["stopped_warning_end_ns"] = end["host_start_ns"]
        if not action["request_after_ns"] <= absent["host_start_ns"]:
            raise Incomplete("stopped read overlaps its one kill input")
        self.save()

    def advance_stopped(self, index):
        before = self.process("before_stopped_phase_" + str(index), absent=True)
        phase = j._wait_phase(self.runner, index, advance=True)
        after = self.process("after_stopped_phase_" + str(index), absent=True)
        record = {"index": index, "before": before, "phase": phase, "after": after}
        self.proof.setdefault("stopped_phases", []).append(record)
        self.save()
        return phase

    def reconnect(self, phase):
        self.process("before_owned_relaunch", absent=True)
        launch = self.lifecycle_once("launch_after_new_warning")
        process = self.process("after_owned_relaunch", different_from=self.data["original_pid"])
        self.data["new_pid"] = process["pid"]
        main = self.driver.observe("relaunch_disconnected_main")
        if main["fields"] != {"connected": False, "screen": "main"}:
            raise Incomplete("new process did not expose disconnected Main")
        self.data["relaunch_main"] = main
        self.save()
        if any(row.get("kind") == "reconnect_after_live_stop" for row in self.driver.actions):
            raise Incomplete("reconnect was already attempted")
        action = self.driver.semantic_click("reconnect_after_live_stop",
            j._selector("btConnect", text="Connect", clickable=True))
        self.proof["reconnect_action"] = action
        self.save()
        result = j._observe_passive_phase(self.runner, self.driver,
            {"screen": "v1", "connected": True, "has_alert": True,
             "band": "ka", "frequency": "34.850", "counter": "1"},
            start_ns=max(action["host_bounds_ns"][1], phase["accepted_ns"]),
            deadline_ns=action["host_bounds_ns"][1] + 60_000_000_000,
            label="new_process_fresh_warning", reconnect=True)
        final_process = self.process("after_fresh_warning")
        if final_process["pid"] != process["pid"]:
            raise Incomplete("app restarted again during its owned reconnect")
        self.proof["fresh_warning"] = result
        self.proof["qualification_closed_ns"] = time.monotonic_ns()
        self.save()
        if not getattr(self.runner.args, "evidence_only", False):
            reject_stale(self.driver.observations, action, phase,
                self.proof["qualification_closed_ns"])
        if not launch["request_after_ns"] <= process["host_start_ns"]:
            raise Incomplete("owned launch overlaps its process observation")


def reject_stale(records, action, phase, close):
    start = max(action["host_bounds_ns"][1], phase["accepted_ns"])
    for row in records:
        if not j._bounds(row.get("host_bounds_ns")):
            raise Incomplete("interruption app observation lacks its actual bounds")
        fields = row.get("fields", {})
        if (start <= row["host_bounds_ns"][0] and row["host_bounds_ns"][1] <= close
                and fields.get("connected") is True and fields.get("has_alert") is True
                and fields.get("frequency") is not None and fields["frequency"] != "34.850"):
            raise BehaviorFailure("reconnected app exposed an observed stale or wrong warning")


def prepare(runner, original, *, startup_file=STARTUP):
    if runner.camera is None or runner.capture_finished or runner.journal is None:
        raise Incomplete("live interruption needs the existing admitted camera and DUT owner")
    baseline = runner.journal.value["baseline"]
    if (baseline["device"].get("proxy_ble") is not True or baseline["obd"].get("enabled") is not False
            or baseline["slots"].get("enabled") is not False):
        raise Incomplete("live interruption requires saved proxy on, OBD/AutoPush off")
    device = AndroidDevice.select(runner.args.android_serial, adb=runner.args.adb,
        observation_backend="observer", observer_apk_sha256=runner.args.android_observer_apk_sha256)
    info, app = device.info(), device.package_info(PACKAGE)
    if info.serial != runner.args.android_serial or (app.version_name, app.version_code) != j.SELECTED_APP_BUILD.get():
        raise Incomplete("live interruption requires its selected installed tablet tuple")
    timeout = device.screen_timeout_ms()
    if type(timeout) is not int or timeout < 1_800_000:
        raise Incomplete("live interruption requires an existing awake timeout, without changing it")
    j._prepare_awake(runner, device, info, backend="observer",
        observer_sha256=runner.args.android_observer_apk_sha256)
    directory = Path(runner.directory) / "jbv1"
    directory.mkdir(mode=0o700)
    # Preserve the known desired return before the once-only startup launch.
    atomic_json(Path(runner.directory) / j.RECOVERY_FILE,
        {"schema": 1, "identity": j._identity(runner.expected), "package": PACKAGE,
         "serial": info.serial, "adb": device.adb, "version_name": app.version_name,
         "version_code": app.version_code, "boot_id": info.boot_id,
         "observation_backend": "observer", "observer_apk_sha256": runner.args.android_observer_apk_sha256,
         "baseline": {"connected": False, "foreground_activity": PACKAGE + "/.MainActivity"},
         "baseline_kind": "explicit_disconnected_Main_return", "settings_intents": [],
         "app_mute_intents": [], "restoration": "required"})
    j.close_returned_main(runner, device, info)
    initial, process = startup_launch(runner, device, info, directory, startup_file=startup_file)
    driver = j.Jbv1Driver(device, directory / "android", session_id="live-stop-" + str(time.monotonic_ns()),
        package=PACKAGE, read_fields=j.read_v1_fields)
    driver._record(initial, "original_disconnected_main")
    proof = {"schema": 1, "identity": j._identity(runner.expected), "checks": [],
        "scope": "one live-warning force-stop, stopped app/source transitions and explicit fresh reconnect; no preference inputs",
        "process_scope": "same-boot process observations at retained boundaries; not continuous process tracing",
        "collection_completed": False, "original_process": process}
    runner.plan["live_interruption"] = {"proof_file": PROOF}
    return directory, driver, proof, timeout


def _run_interruption(runner, original):
    directory, driver, proof, timeout = prepare(runner, original)
    nav, error = None, None
    try:
        audio = runner.http.request("/api/audio/settings")
        display = runner.http.display()
        slots = runner.http.request("/api/autopush/slots")
        if any(audio.get(k) is not False for k in ("alertVolumeFadeEnabled", "speedMuteEnabled", "stealthEnabled")):
            raise Incomplete("live interruption requires existing quiet policies off")
        proof["fixture_before"] = {"audio": audio, "display": display, "slots": slots,
            "screen_timeout_ms": timeout, "preference_inputs": 0}
        normal = runner.mode("normal")
        proof["normal_before"] = normal
        runner.replay = ReplaySession(Path(runner.args.replay_executable), directory / "replay", "jbv1",
            authored=jbv1_scenario(live_seconds=600))
        atomic_json(runner.replay.out_dir / "detector-state.json", original)
        nav = Interruption(runner, driver, proof, original)
        nav.data["source_started"] = True
        nav.save()
        runner.replay.start()
        proof["initial_idle"] = runner.replay.release_after_idle(3, pump=runner.pump)
        j._wait_phase(runner, 0)
        hidden = [e for e in runner.replay.events if e.get("state") == "advertising_state"][-1]
        if not (hidden.get("hiddenAfterSubscribe") is True and hidden.get("advertising") is False
                and hidden.get("hideAfterSubscribeConfigured") is True and hidden.get("displaySubscribed") is True):
            raise Incomplete("upstream fixture was not hidden before actual app connection")
        nav.source()
        connect = driver.semantic_click("initial_connect", j._selector("btConnect", text="Connect", clickable=True))
        j._wait_navigation(runner, driver, connect, {"connected": True, "has_alert": False}, label="initial_connected", seconds=60)
        phase = j._wait_phase(runner, 1, advance=True)
        proof["original_warning"] = j._wait_app(runner, driver,
            {"screen": "v1", "connected": True, "has_alert": True, "band": "ka", "frequency": "34.700", "counter": "1"},
            start_ns=phase["accepted_ns"], label="live_original_warning")
        nav.kill_live()
        nav.advance_stopped(2)
        phase = nav.advance_stopped(3)
        nav.reconnect(phase)
        for index in (4, 5, 6):
            phase = j._wait_phase(runner, index, advance=True)
            expected = {"connected": True, "has_alert": index == 5}
            if index == 5:
                expected.update(band="ka", frequency="34.700", counter="1")
            j._observe_passive_phase(runner, driver, expected, start_ns=phase["accepted_ns"], label="tail_" + str(index))
            nav.source()
        after = runner.status()
        if any(after[k] != normal[k] for k in ("git", "image", "boot", "mode", "slot", "persist", "enabled")):
            raise Incomplete("DUT boot/configuration changed during process interruption")
        proof["normal_after"] = after
        proof["collection_completed"] = True
    except BaseException as exc:
        error = exc
        proof["collection_error"] = type(exc).__name__ + ": " + str(exc)
    finally:
        try:
            if runner.replay is not None:
                replay = runner.replay
                result = replay.finish(proof["collection_completed"])
                if result.get("graceful_stop_confirmed") is True:
                    runner.replay = None
                proof["source_artifacts"] = {name: sha(replay.out_dir / name) for name in
                    ("v1replay.log", "behavior_replay_result.json", "detector-state.json", "replay_scenario.json", "launch-intent.json")}
                try:
                    proof["source_history"] = source_history(replay.events, original, final=True)
                    if (result.get("graceful_stop_confirmed") is not True
                            or not j._same(json.loads((replay.out_dir / "detector-state.json").read_bytes()), original)):
                        raise Incomplete("source did not persist the complete original model and stop")
                    if nav is not None:
                        nav.data["restoration"] = "verified"
                        nav.save()
                    if result.get("lifecycle_completed") is not True:
                        raise Incomplete("all original source phases did not complete")
                    proof["checks"].append({"check": SOURCE, "result": "PASS"})
                except BaseException as exc:
                    proof["checks"].append({"check": SOURCE, "result": "FAIL" if isinstance(exc, BehaviorFailure) else "INCOMPLETE", "reason": str(exc)})
                    proof["collection_completed"] = False
        except BaseException as exc:
            error = error or exc
            proof["collection_completed"] = False
            proof["source_finish_error"] = type(exc).__name__ + ": " + str(exc)
            proof["checks"].append({"check": SOURCE, "result": "INCOMPLETE", "reason": proof["source_finish_error"]})
        proof.update(android_observations=driver.observations, android_actions=driver.actions,
            android_observation_errors=driver.observation_errors)
        if not getattr(runner.args, "evidence_only", False):
            proof["checks"].append({"check": CHECK, "result": "PASS" if proof["collection_completed"] else
                "FAIL" if isinstance(error, BehaviorFailure) else "INCOMPLETE", "reason": proof.get("collection_error", "actual live stop and fresh warning")})
        if nav is not None:
            nav.data["collection_completed"] = proof["collection_completed"]
            nav.save()
        atomic_json(Path(runner.directory) / PROOF, proof)
        runner.checks.extend(proof["checks"])
    if error is not None:
        raise error
    if not proof["collection_completed"]:
        raise Incomplete("live interruption or source lifecycle remains incomplete")
    runner.observe_replay_target()
    proof["fixture_after"] = {"audio": runner.http.request("/api/audio/settings"), "display": runner.http.display(),
        "slots": runner.http.request("/api/autopush/slots"), "screen_timeout_ms": driver.device.screen_timeout_ms(), "preference_inputs": 0}
    if not j._same(proof["fixture_before"], proof["fixture_after"]):
        proof["collection_completed"] = False
        atomic_json(Path(runner.directory) / PROOF, proof)
        raise BehaviorFailure("process-only interruption changed an admitted fixture preference")
    atomic_json(Path(runner.directory) / PROOF, proof)
    return []


PROCESS_STAGES = ("before_live_stop", "after_live_stop", "after_stopped_warning",
    "before_stopped_phase_2", "after_stopped_phase_2", "before_stopped_phase_3", "after_stopped_phase_3",
    "before_owned_relaunch", "after_owned_relaunch", "after_fresh_warning")


def causal_joins(proof, owner, events, controls):
    """Require every collected boundary rather than a matching final warning."""
    processes = owner.get("process_reads", [])
    if [row.get("label") for row in processes] != list(PROCESS_STAGES):
        raise Incomplete("live interruption lacks its complete declared process stage set")
    named = {row["label"]: row for row in processes}
    old, new, boot = owner.get("original_pid"), owner.get("new_pid"), owner["boot_id"]
    for row in processes:
        if not j._bounds([row.get("host_start_ns"), row.get("host_end_ns")]) or row.get("package") != PACKAGE:
            raise Incomplete("process source lacks canonical package and time bounds")
        if row["label"] in {"before_live_stop", "after_owned_relaunch", "after_fresh_warning"}:
            wanted = old if row["label"] == "before_live_stop" else new
            if not running(row, boot) or row["pid"] != wanted:
                raise Incomplete("running process does not match its original/new owner")
        elif not stopped(row, boot):
            raise Incomplete("stopped interval has a running/unknown process or another boot")
    if type(old) is not int or type(new) is not int or old == new:
        raise Incomplete("live interruption did not establish a different process")
    if any(b["host_start_ns"] < a["host_end_ns"] for a, b in zip(processes, processes[1:])):
        raise Incomplete("process source ordering regressed or overlapped")
    inputs = owner.get("inputs", [])
    if [row.get("kind") for row in inputs] != ["stop_live", "launch_after_new_warning"]:
        raise Incomplete("live interruption lacks exactly one kill and one relaunch")
    for row in inputs:
        if type(row.get("attempts")) is not int or row["attempts"] != 1 or not j._bounds(
                [row.get("request_before_ns"), row.get("request_after_ns")]):
            raise Incomplete("lifecycle input is repeated or lacks actual bounds")
    kill, launch = inputs
    records = proof.get("android_observations", [])
    original = owner.get("before_stop_ui")
    first = j.accepted_phase(events, 1)
    if (not isinstance(original, dict) or original not in records or first is None
            or not j._bounds(original.get("host_bounds_ns"))
            or original["host_bounds_ns"][0] < first["accepted_ns"]
            or original["host_bounds_ns"][1] > named["before_live_stop"]["host_start_ns"]
            or named["before_live_stop"]["host_end_ns"] > kill["request_before_ns"]
            or kill["request_after_ns"] > named["after_live_stop"]["host_start_ns"]):
        raise Incomplete("one kill is not bound to the actual prior warning and stopped process")
    expected_old = {"screen": "v1", "connected": True, "has_alert": True, "band": "ka", "frequency": "34.700", "counter": "1"}
    if any(original["fields"].get(k) != v for k, v in expected_old.items()):
        raise Incomplete("pre-kill observation is not the original actual warning")
    if (proof.get("stopped_warning_start_ns") != named["after_live_stop"]["host_end_ns"]
            or proof.get("stopped_warning_end_ns") != named["after_stopped_warning"]["host_start_ns"]
            or not 1_000_000_000 <= proof["stopped_warning_end_ns"] - proof["stopped_warning_start_ns"] <= 2_000_000_000):
        raise Incomplete("physical warning window lacks the complete stopped-process boundary")
    phases = proof.get("stopped_phases", [])
    if [row.get("index") for row in phases] != [2, 3] or len(controls) != 6:
        raise Incomplete("stopped source lacks both declared transitions and full phase controls")
    delivered = {index: j.accepted_phase(events, index) for index in range(7)}
    if any(value is None for value in delivered.values()):
        raise Incomplete("interruption source does not retain all seven complete accepted phases")
    for index, control in enumerate(controls, 1):
        phase = delivered[index]
        if (control.get("control_sequence") != index or control.get("expected_phase") != "external_" + str(index)
                or not j._bounds([control.get("request_before_ns"), control.get("request_after_ns")])
                or not delivered[index-1]["accepted_ns"] <= control["request_before_ns"] <= phase["request"]["requestedHostMonotonicNs"]
                or phase["accepted_ns"] < control["request_before_ns"]):
            raise Incomplete("native delivered source phases do not rejoin every one-shot phase control")
    for recorded, index in zip(phases, (2, 3)):
        phase = j.accepted_phase(events, index)
        before, after = named["before_stopped_phase_"+str(index)], named["after_stopped_phase_"+str(index)]
        control = controls[index-1]
        if (phase is None or control.get("expected_phase") != "external_" + str(index)
                or control.get("control_sequence") != index
                or not j._bounds([control.get("request_before_ns"), control.get("request_after_ns")])
                or not before["host_end_ns"] <= control["request_before_ns"] <= control["request_after_ns"] <= after["host_start_ns"]
                or not control["request_before_ns"] <= phase["request"]["requestedHostMonotonicNs"] <= phase["accepted_ns"] <= after["host_start_ns"]
                or not j._same(recorded, {"index": index, "before": before, "phase": {**phase, "control": control}, "after": after})):
            raise Incomplete("clear/new source delivery is not within its actual stopped-process reads")
    second, third = j.accepted_phase(events, 2), j.accepted_phase(events, 3)
    if (proof["stopped_warning_end_ns"] > second["request"]["requestedHostMonotonicNs"]
            or named["before_owned_relaunch"]["host_end_ns"] > launch["request_before_ns"]
            or third["accepted_ns"] > launch["request_before_ns"]
            or launch["request_after_ns"] > named["after_owned_relaunch"]["host_start_ns"]):
        raise Incomplete("new warning was not delivered before the owned cold relaunch")
    main = owner.get("relaunch_main")
    action = proof.get("reconnect_action", {})
    if (main not in records or main.get("fields") != {"connected": False, "screen": "main"}
            or not j._bounds(main.get("host_bounds_ns")) or not j._bounds(action.get("host_bounds_ns"))
            or main["host_bounds_ns"][0] < named["after_owned_relaunch"]["host_end_ns"]
            or main["host_bounds_ns"][1] > action["host_bounds_ns"][0]
            or [row.get("kind") for row in proof.get("android_actions", [])] != ["initial_connect", "reconnect_after_live_stop"]):
        raise Incomplete("fresh disconnected Main does not authorize the one reconnect")
    for control in proof["android_actions"]:
        receipt = control.get("control_receipt") or {}
        sources = [row for row in records if row.get("source_id") == control.get("source_id")]
        if (control.get("input_method") != "semantic_click" or receipt.get("control_action") != "click"
                or any(receipt.get(k) is not True for k in ("response_admitted", "action_attempted", "accepted"))
                or receipt.get("target_resource_id") != PACKAGE + ":id/btConnect"
                or len(sources) != 1 or sources[0].get("fields") != {"connected": False, "screen": "main"}
                or control.get("target", {}).get("resource_id") != PACKAGE + ":id/btConnect"
                or control.get("target", {}).get("text") != "Connect"
                or control.get("boot_id") != boot or control.get("session_id") != owner["session_id"]
                or receipt.get("observer_apk_sha256") != owner["observer_apk_sha256"]
                or control.get("raw_source", {}).get("sha256") != sources[0].get("ui_xml_sha256")
                or sources[0]["host_bounds_ns"][1] > control["host_bounds_ns"][0]):
            raise Incomplete("Connect lacks its actual admitted native receipt and raw Main source")
    initial_process = proof.get("original_process", {})
    if (not running(initial_process, boot) or initial_process["pid"] != old
            or not j._bounds([initial_process.get("host_start_ns"), initial_process.get("host_end_ns")])
            or initial_process["host_end_ns"] > proof["android_actions"][0]["host_bounds_ns"][0]):
        raise Incomplete("initial actual process does not bind the first Connect and later kill")
    start = max(third["accepted_ns"], action["host_bounds_ns"][1])
    returned = j.grade_state(records, {**expected_old, "frequency": "34.850"},
        session_id=owner["session_id"], boot_id=boot, package=PACKAGE,
        start_ns=start, deadline_ns=action["host_bounds_ns"][1]+60_000_000_000)
    j._require_pass(returned)
    if (not j._same(returned.get("witness"), proof.get("fresh_warning", {}).get("witness"))
            or returned["witness"]["host_bounds_ns"][1] > named["after_fresh_warning"]["host_start_ns"]
            or named["after_fresh_warning"]["host_end_ns"] > proof.get("qualification_closed_ns", 0)):
        raise Incomplete("fresh warning does not rejoin its new-process read and collection boundary")
    reject_stale(records, action, third, proof["qualification_closed_ns"])
    return first


def grade_physical(rows, start, end, expected):
    report = {"check": PHYSICAL, "result": "INCOMPLETE", "window_ns": [start, end],
        "native_frames": len(rows), "scope": "every retained camera exposure between stopped-process boundary reads; no RF/audio/latency claim"}
    if (not j._bounds([start, end]) or len(rows) < 3
            or any(type(row.get("host_monotonic_ns")) is not int
                or not start <= row["host_monotonic_ns"] <= end for row in rows)
            or rows[0]["host_monotonic_ns"] - start > 10_000_000
            or end - rows[-1]["host_monotonic_ns"] > 10_000_000):
        return {**report, "reason": "camera lacks complete edge coverage"}
    gaps = []
    for a, b in zip(rows, rows[1:]):
        gap = b.get("host_monotonic_ns", 0) - a.get("host_monotonic_ns", 0)
        if type(a.get("frame_seq")) is not int or type(b.get("frame_seq")) is not int or b["frame_seq"] != a["frame_seq"] + 1 or not 0 < gap <= 10_000_000:
            return {**report, "reason": "camera has an omitted exposure or excessive gap"}
        gaps.append(gap)
    wanted = {**expected, "physical_muted": False}
    complete = [row for row in rows if _visible(row) and all(row.get(k) is not None for k in wanted)]
    wrong = [row for row in complete if any(row[k] != v for k, v in wanted.items())]
    unknown = len(rows) - len(complete)
    return {**report, "result": "FAIL" if wrong else "INCOMPLETE" if unknown else "PASS",
        "wrong_frames": wrong[:3], "unreadable_frames": unknown, "expected": wanted,
        "max_capture_gap_ns": max(gaps), "first_frame": rows[0]["frame_seq"], "last_frame": rows[-1]["frame_seq"]}


def analyze_interruption(directory, *, frames_factory=RecordedFrames):
    directory = Path(directory)
    proof = json.loads((directory / PROOF).read_bytes())
    owner = json.loads((directory / OWNER).read_bytes())
    plan = json.loads((directory / "observations.json").read_bytes())
    if (proof.get("collection_completed") is not True or owner.get("collection_completed") is not True
            or owner.get("restoration") != "verified" or plan.get("capture_completed") is not True
            or not j._same(proof.get("identity"), plan.get("identity"))
            or not isinstance(proof.get("fixture_before"), dict)
            or proof["fixture_before"].get("preference_inputs") != 0
            or not j._same(proof.get("fixture_before"), proof.get("fixture_after"))):
        raise Incomplete("interruption needs complete identity-bound source/model/preferences and camera admission")
    from jbv1_fixture import admit_model_copy
    admit_model_copy(directory,"jbv1-live-interruption",owner["original_model"])
    replay_dir = directory / "jbv1/replay"
    for name, digest in proof["source_artifacts"].items():
        if Path(name).name != name or (replay_dir / name).is_symlink() or sha(replay_dir / name) != digest:
            raise Incomplete("immutable source artifact changed")
    replay = json.loads((replay_dir / "behavior_replay_result.json").read_bytes())
    events = replay["events"]
    raw = [json.loads(line.split("V1REPLAY_EVENT ", 1)[1]) for line in (replay_dir / "v1replay.log").read_text().splitlines() if "V1REPLAY_EVENT " in line]
    if not j._same(raw, [{k: v for k, v in e.items() if k != "observerHostMonotonicNs"} for e in events]):
        raise Incomplete("source result does not rejoin every native log row")
    source_history(events, owner["original_model"], final=True)
    if (replay.get("lifecycle_completed") is not True or replay.get("graceful_stop_confirmed") is not True
            or not j._same(json.loads((replay_dir / "detector-state.json").read_bytes()), owner["original_model"])):
        raise Incomplete("final source lacks complete lifecycle and original persisted full model")
    for row in proof["android_observations"]:
        name = row["ui_xml_path"]
        path = directory / "jbv1/android" / name
        if Path(name).name != name or path.is_symlink() or sha(path) != row["ui_xml_sha256"]:
            raise Incomplete("original app XML changed")
        ui = SimpleNamespace(nodes=parse_ui(path.read_text()), foreground_activity=row["foreground_activity"])
        if not j._same(j.read_v1_fields(ui), row["fields"]):
            raise Incomplete("app fields do not reproject from actual native XML")
    phase = causal_joins(proof, owner, events, replay.get("control_requests", []))
    start, end = proof["stopped_warning_start_ns"], proof["stopped_warning_end_ns"]
    rows = frames_factory(directory / "camera").native_observations(start, end, j.observe_jbv1_primary)
    atomic_json(directory / "jbv1/stopped-warning-pixels.json", {"window_ns": [start, end], "observations": rows})
    result = grade_physical(rows, start, end, phase["expected"])
    atomic_json(directory / "jbv1/live-interruption-physical.json", result)
    return [result]


def load_interruption_model(value, *, expected_sha256=None):
    from jbv1_fixture import load_standard_model
    return load_standard_model(value,expected_sha256=expected_sha256)


def run_interruption(runner):
    from jbv1_fixture import copy_model
    fixture=copy_model(runner,"jbv1-live-interruption",loader=load_interruption_model)
    return _run_interruption(runner,fixture["model"])


def assert_restored(runner):
    # The shared restore_android owner independently restores screen timeout
    # when this guard refuses an unresolved source or an unknown process.
    path=Path(runner.directory)/OWNER
    startup_path=Path(runner.directory)/STARTUP
    if not path.exists() and not startup_path.exists():return "not_needed"
    startup=json.loads(startup_path.read_bytes()) if startup_path.exists() else {}
    if startup.get("state")!="Main_and_process_verified":
        raise Incomplete("startup has no verified Main/process owner before app stop")
    owner=json.loads(path.read_bytes()) if path.exists() else None
    binding=owner if owner is not None else startup
    if owner is not None:
        if owner.get("source_started") is not False and (owner.get("source_started") is not True or owner.get("restoration")!="verified"):
            raise Incomplete("live interruption source remains unverified before app stop")
        stop=[row for row in owner.get("inputs",[]) if row.get("kind")=="stop_live"]
        launch=[row for row in owner.get("inputs",[]) if row.get("kind")=="launch_after_new_warning"]
        if stop and owner.get("stop_verified") is not True:
            raise Incomplete("single kill has no positive stopped read; no repeat stop")
        expected=owner.get("new_pid") if launch else owner.get("original_pid")
    else:expected=startup.get("pid")
    if type(expected) is not int or binding.get("identity")!=j._identity(runner.expected):
        raise Incomplete("current app process has no bound owner")
    device=AndroidDevice.select(binding["serial"],adb=binding["adb"],observation_backend="observer",
        observer_apk_sha256=binding["observer_apk_sha256"])
    actual=device.process_state(PACKAGE)
    if not (stopped(actual,binding["boot_id"]) or running(actual,binding["boot_id"]) and actual["pid"]==expected):
        raise Incomplete("current process is outside the latest owned launch; refusing app stop")
    return "verified"
