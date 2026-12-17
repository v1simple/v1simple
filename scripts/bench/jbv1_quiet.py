"""One preserving local-fade / real JBV1 / local-fade ownership witness.

The existing camera-skipped Runner owns USB, DUT and app/awake recovery.
This suite grades one bounded source/UI ownership case, without an audio or latency claim.
"""
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import re
from types import SimpleNamespace
import time

from android import AndroidDevice, parse_ui
from behavior_capture import ReplaySession, jbv1_scenario
from behavior_state import BehaviorFailure, Incomplete, atomic_json
import jbv1 as j
from jbv1_controls import _command_valid, grade_volume_round_trip
from jbv1_programming_contract import MUTATIONS

CHECK = "jbv1_quiet_phone_handoff"
RESTORE = "jbv1_quiet_model_restoration"
SOURCE = "jbv1_quiet_source_lifecycle"
OWNER = "jbv1-quiet-recovery.json"
CHECKS = (CHECK, RESTORE, SOURCE, "jbv1_android_restoration")
PATCH = {"alertVolumeFadeEnabled": True, "alertVolumeFadeDelaySec": 1,
         "alertVolumeFadeVolume": 1, "speedMuteEnabled": False, "stealthEnabled": False}
CURRENT = {"mainVolume", "mutedVolume"}


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def source_history(events, original, intents, *, final=False, restored=False, recovery_only=False,
                   detach_before_ns=None):
    """Audit every callback, including changed-then-restored interleavings.

    The authored source uses one generic ESP command origin. The receipt does
    not pretend that origin itself distinguishes the phone from local policy.
    """
    commands = [(n, e) for n, e in enumerate(events) if e.get("state") == "detector_command"]
    if detach_before_ns is not None and (type(detach_before_ns) is not int or detach_before_ns <= 0):
        raise Incomplete("ownership detach boundary is not an actual positive request time")
    detach = detach_before_ns if detach_before_ns is not None else 2**63-1
    if not commands:
        raise Incomplete("ownership source has no actual model callback")
    anchor, first = commands[0]
    generation, seq, stamp = first.get("transportGeneration"), 0, 0
    if type(generation) is not int or generation < 0:
        raise Incomplete("ownership source lacks its actual transport generation")
    boundary = len(events)
    if final:
        stopping = [(n, e) for n, e in enumerate(events) if e.get("state") == "stopping"]
        if (len(stopping) != 1 or stopping[0][1].get("sessionTransportActive") is not True
                or [n for n, e in enumerate(events) if e.get("state") == "stopped"] != [len(events)-1]):
            raise Incomplete("ownership source lacks a unique active native stop and final drain")
        boundary = stopping[0][0]
    previous, writes, phone_seen = deepcopy(original), [], False
    for index, event in enumerate(events[anchor:], anchor):
        if (event.get("state") == "session_transport" and event.get("active") is not True
                and index < boundary):
            raise Incomplete("ownership source retired before its closed observation")
        if event.get("state") != "detector_command":
            continue
        when, sequence = event.get("hostMonotonicNs"), event.get("commandSequence")
        if (index >= boundary or type(when) is not int or when < stamp or type(sequence) is not int
                or sequence != seq+1 or type(event.get("transportGeneration")) is not int
                or event["transportGeneration"] != generation):
            raise Incomplete("ownership callback sequence, time, generation or stop boundary changed")
        stamp, seq = when, sequence
        expected = deepcopy(previous)
        command = event.get("commandID")
        if command == 0x39:
            try:
                payload = bytes.fromhex(event["payloadHex"])
            except (KeyError, TypeError, ValueError) as exc:
                raise Incomplete("ownership volume command has malformed framing") from exc
            if (len(payload) != 3 or payload[1] != original["mutedVolume"] or payload[2] & 4
                    or not _command_valid(event, 0x39, payload)):
                raise BehaviorFailure("ownership volume write changed mute/SAVE or was not canonical and accepted")
            main = payload[0]
            matching = [intent for intent in intents if intent.get("target") == main
                        and type(intent.get("dispatch_before_ns")) is int
                        and intent["dispatch_before_ns"] <= when <= intent["deadline_ns"]]
            if main == 6:
                if not phone_seen and (not matching or any(i.get("kind") != "phone_choice" for i in matching)):
                    raise BehaviorFailure("phone-choice volume has no owned once-only input intent")
                phone_seen = True
            elif main == 4:
                if phone_seen and not recovery_only and (not matching or any(i.get("kind") != "restore_original" for i in matching)):
                    raise BehaviorFailure("old volume four was replayed outside the owned cleanup")
            elif main == 1 and phone_seen and when < detach and not recovery_only:
                raise BehaviorFailure("local reduction overrode the confirmed phone choice before its detach request")
            elif main != 1:
                raise BehaviorFailure("local/phone ownership changed an unowned volume")
            expected.update(mainVolume=main, mutedVolume=payload[1])
            writes.append({"event_index": index, "main": main, "event": deepcopy(event)})
        elif command == 0x33:
            if not _command_valid(event, command, b""):
                raise Incomplete("unchanged display-on command is not canonical")
        elif command in MUTATIONS or command == 0x13:
            raise BehaviorFailure("ownership witness received an unowned detector mutation")
        if not j._same(event.get("modelState"), expected):
            raise BehaviorFailure("ownership source changed a saved or unrelated model field")
        previous = expected
    first_phone = next((w["event"]["hostMonotonicNs"] for w in writes if w["main"] == 6), None)
    cleanup = min((i["dispatch_before_ns"] for i in intents if i.get("kind") == "restore_original"), default=2**63-1)
    if first_phone is not None and not recovery_only:
        attached = j.display_feedback(events, after_ns=first_phone, before_ns=min(detach,cleanup)-1)
        confirmed = [f["event"]["hostMonotonicNs"] for f in attached
                     if (f["main_volume"],f["mute_volume"],f["muted"]) == (6,0,False)]
        # An older packet can finish queueing after the command callback. The
        # first actual six/zero packet retires that ambiguity; later contrary
        # feedback cannot be hidden by another matching point observation.
        if confirmed and any((f["main_volume"],f["mute_volume"],f["muted"]) != (6,0,False)
                             for f in attached if f["event"]["hostMonotonicNs"] >= min(confirmed)):
            raise BehaviorFailure("returned volume contradicted the phone choice before its detach request")
        feedback = j.display_feedback(events, after_ns=first_phone, before_ns=cleanup-1)
        six = [f["event"]["hostMonotonicNs"] for f in feedback if f["main_volume"] == 6]
        if six and any(f["main_volume"] == 4 and f["event"]["hostMonotonicNs"] > min(six) for f in feedback):
            raise BehaviorFailure("accepted feedback replayed the retired volume four after confirmed phone choice")
    if restored and not j._same(previous, original):
        raise Incomplete("ownership source has not returned all original detector values")
    return {"generation": generation, "model": previous, "writes": writes,
            "anchor_index": anchor, "last_sequence": seq, "native_stop_index": boundary if final else None}


def _volume_refused(driver, error, prior):
    """Require the observer's complete refusal before any click was attempted."""
    receipt, raw = error.control_receipt, error.raw_control_response
    if (error.code != "controller_rejected_or_uncertain" or receipt.get("response_admitted") is not True
            or len(driver.actions) != prior + 1 or not driver.observations or not isinstance(raw, str)
            or receipt.get("input_method") != "semantic_click" or not j._same(receipt.get("target_steps"), 0)
            or receipt.get("observer_apk_sha256") != driver.device.observer_apk_sha256
            or not isinstance(receipt.get("request"), str) or not re.fullmatch(r"[a-f0-9]{32}", receipt["request"])):
        return False
    fields = dict(control_protocol="4", control_version=j.OBSERVER_VERSION, control_action="click",
                  control_error="target_not_unique", action_id="16", action_attempted="false", accepted="unknown",
                  before_ns="0", action_start_ns="0", action_end_ns="0", target_role="anchor",
                  target_actions="", target_base64="", guard_checked="unknown", request=receipt["request"])
    for flag in ("checkable", "checked", "clickable", "enabled", "long_clickable", "scrollable", "visible"):
        fields["target_" + flag] = "unknown"
    for key in ("device_start_ns", "device_end_ns"):
        if not isinstance(receipt.get(key), str) or not re.fullmatch(r"[1-9][0-9]{0,18}", receipt[key]):
            return False
        fields[key] = receipt[key]
    lines = raw.splitlines()
    if (int(fields["device_start_ns"]) > int(fields["device_end_ns"])
            or any(receipt.get(k) != v for k, v in fields.items())
            or not lines or lines[-1] != "INSTRUMENTATION_CODE: 0"
            or sorted(lines[:-1]) != sorted(f"INSTRUMENTATION_RESULT: {k}={v}" for k, v in fields.items())):
        return False
    action, source = driver.actions[-1], driver.observations[-1]
    return (action.get("kind") == "open_phone_volume" and action.get("error_code") == error.code
            and action.get("outcome") == "error" and "source_capture_error" not in action
            and (action.get("target") or {}).get("resource_id") == j.PACKAGE + ":id/audioButton"
            and action.get("control_receipt") == dict(receipt) and action.get("source_id") == source["source_id"]
            and action.get("raw_control_response", {}).get("sha256") == hashlib.sha256(raw.encode()).hexdigest()
            and action.get("raw_source", {}).get("sha256") == source["ui_xml_sha256"]
            and action["session_id"] == source["session_id"] == driver.session_id
            and action["boot_id"] == source["boot_id"] == driver.boot_id
            and j._bounds(action["host_bounds_ns"]) and source["host_bounds_ns"][1] <= error.host_start_ns
            and action["host_bounds_ns"] == [error.host_start_ns, error.host_end_ns])


class Handoff:
    def __init__(self, runner, driver, proof, original):
        self.runner, self.driver, self.proof = runner, driver, proof
        self.evidence_only = getattr(getattr(runner, "args", None), "evidence_only", False)
        self.original = deepcopy(original)
        if ((original.get("mainVolume"), original.get("mutedVolume"), original.get("savedMainVolume"),
             original.get("savedMutedVolume")) != (4, 0, 4, 0)):
            raise Incomplete("selected ownership witness requires the original current/saved pair four/zero")
        self.path = Path(runner.directory)/OWNER
        self.data = {"schema": 1, "identity": j._identity(runner.expected), "original_model": original,
                     "session_id": driver.session_id, "boot_id": driver.boot_id,
                     "intents": [], "restoration": "required", "collection_completed": False}
        self.save()

    def save(self):
        atomic_json(self.path, self.data)
        atomic_json(Path(self.runner.directory)/"jbv1/quiet-handoff.json", self.proof)

    def current(self, *, recovery_only=False):
        j._pump(self.runner)
        # The recovery audit still enforces identity, framing, owned current
        # volumes and every saved/unrelated field. Fade timing belongs to review.
        return source_history(self.runner.replay.events, self.original, self.data["intents"],
                              recovery_only=recovery_only or self.evidence_only,
                              detach_before_ns=self.data.get("detach_intent",{}).get("request_before_ns"))

    def pair(self, main, *, after_ns, label, phase_index=None, seconds=15):
        deadline = after_ns+int(seconds*1e9)
        feedback_start = after_ns
        if self.evidence_only:
            # Hold beyond the one-second fade delay regardless of what the
            # DUT writes. Retain the actual feedback even if it never writes.
            self.runner.wait(2)
            feedback_start = max(after_ns, time.monotonic_ns())
        while time.monotonic_ns() < deadline:
            history = self.current()
            matches = j.display_feedback(self.runner.replay.events, after_ns=feedback_start, before_ns=deadline)
            writes = [w for w in history["writes"] if w["event"]["hostMonotonicNs"] >= after_ns]
            if not self.evidence_only:
                matches = [f for f in matches if (f["main_volume"], f["mute_volume"], f["muted"]) == (main, 0, False)]
                writes = [w for w in writes if w["main"] == main]
                if history["model"]["mainVolume"] != main or (main != 6 and not writes):
                    matches = []
            if matches and (not writes or matches[-1]["event"]["hostMonotonicNs"] >= writes[-1]["event"]["hostMonotonicNs"]):
                stamp = max(after_ns, matches[-1]["event"]["hostMonotonicNs"],
                            writes[-1]["event"]["hostMonotonicNs"] if writes else after_ns)
                result = {"label": label, "phase_index": phase_index, "start_ns": after_ns,
                          "model": history["model"], "feedback": matches[-1],
                          "write": writes[-1] if writes else None, "accepted_after_ns": stamp,
                          "observed_until_ns": time.monotonic_ns(), "deadline_ns": deadline}
                self.proof.setdefault("witnesses", []).append(result)
                self.save()
                return result
            self.runner.wait(.05)
        raise Incomplete("no complete actual volume feedback witness for "+label)

    def open_volume(self, label, *, recovery_only=False):
        if getattr(self, "_volume_unconfirmed", False):
            raise Incomplete("Previous volume opening has no confirmed dialog")
        current = self.current(recovery_only=recovery_only)["model"]
        driver = self.driver
        activity = j.PACKAGE + "/.V1Screen"
        selector = j._selector("audioButton", clickable=True)
        session, boot, helper = driver.session_id, driver.boot_id, driver.device.observer_apk_sha256
        after = 0

        def ready(snapshot):
            button = snapshot.select_unique(j._selector("audioButton"))
            fields = driver.read_fields(snapshot)
            if (driver.session_id != session or not boot or snapshot.boot_id != boot or driver.boot_id != boot
                    or not helper or snapshot.observer_apk_sha256 != helper or driver.device.observer_apk_sha256 != helper
                    or snapshot.foreground_activity != activity or snapshot.host_start_ns < after
                    or fields.get("screen") != "v1" or fields.get("connected") is not True
                    or not button.enabled or not button.clickable or 16 not in button.action_ids):
                raise Incomplete("Volume control lost its connected V1 screen or target")
            return True

        self._volume_unconfirmed = True
        prior = len(driver.actions)
        try:
            action = driver.semantic_click(label, selector, snapshot_ready=ready)
        except j.AndroidControlError as exc:
            if recovery_only or label != "open_phone_volume" or not _volume_refused(driver, exc, prior):
                raise
            after = exc.host_end_ns
            action = driver.semantic_click(label, selector, snapshot_ready=ready, deadline_ns=after+10_000_000_000)
        result = j._wait_navigation(self.runner, self.driver, action,
            {"screen": "volume", "app_muted": False, "main_volume": current["mainVolume"],
             "mute_volume": current["mutedVolume"]}, label=label+"_readback")
        if (result["witness"]["foreground_activity"] != activity
                or result["witness"]["observer_apk_sha256"] != helper):
            raise Incomplete("Volume readback changed activity or observer")
        self._volume_unconfirmed = False
        return result["witness"]

    def set_main(self, target, kind, *, recovery_only=False):
        if any(intent.get("kind") == kind for intent in self.data["intents"]):
            raise Incomplete("this owned slider input was already attempted and cannot be retried")
        before = self.driver.observe(kind+"_baseline")
        model = self.current(recovery_only=recovery_only)["model"]
        fields = before.get("fields", {})
        if (fields.get("screen") != "volume" or fields.get("app_muted") is not False
                or (fields.get("main_volume"), fields.get("mute_volume")) != (model["mainVolume"], 0)):
            raise Incomplete("ownership slider has no independent same-model dialog baseline")
        capture_choice = self.evidence_only and kind == "phone_choice" and not recovery_only
        if capture_choice:
            prior = j.display_feedback(self.runner.replay.events, after_ns=1, before_ns=time.monotonic_ns())
            if (not prior or prior[-1]["main_volume"] != model["mainVolume"]
                    or prior[-1]["mute_volume"] != 0 or prior[-1]["muted"]):
                raise Incomplete("phone slider lacks matching detector feedback before input")
        controls = [node for node in parse_ui((self.driver.directory/before["ui_xml_path"]).read_text())
                    if j._selector("sbAlertV1", class_name="android.widget.SeekBar").matches(node)]
        if (len(controls) != 1 or 16908349 not in controls[0].action_ids or controls[0].range_info is None
                or dict(controls[0].range_info) != {"type": 0, "min": 0.0, "max": 9.0,
                                                    "current": float(model["mainVolume"])}):
            raise Incomplete("selected detector slider lacks its actual zero-through-nine range")
        intent = {"kind": kind, "target": target, "before_model": deepcopy(model), "before_ui": before,
                  "dispatch_before_ns": time.monotonic_ns(), "deadline_ns": time.monotonic_ns()+45_000_000_000,
                  "state": "intent", "input_attempts": 1}
        self.data["intents"].append(intent)
        self.save()
        try:
            action = self.driver.semantic_set_progress(kind, j._selector("sbAlertV1", class_name="android.widget.SeekBar"), target)
            intent.update(state="responded", action=action)
            self.save()
        except BaseException as exc:
            intent.update(state="uncertain", error=type(exc).__name__+": "+str(exc),
                          retained_actions=deepcopy(self.driver.actions))
            self.save()
            raise
        deadline = action["host_bounds_ns"][1]+45_000_000_000
        intent["deadline_ns"] = deadline
        self.save()
        if capture_choice:
            slider_receipt(action, self.driver.directory)
            panel = j._wait_navigation(self.runner, self.driver, action,
                {"screen": "volume", "app_muted": False}, label="phone_choice_observed")
            result = {"result": "CAPTURED", "action": action, "witness": panel["witness"]}
            intent.update(state="captured", result=result, response_end_event_count=len(self.runner.replay.events))
            self.save()
            return result

        def judge(**window):
            self.current(recovery_only=recovery_only)
            return grade_volume_round_trip(before, action, self.runner.replay.events, self.driver.observations,
                channel="main", value=target, before_model=model, require_volume_query=False,
                require_saved_readback=False, save=False, **window)
        result = j._wait_transaction(self.runner, self.driver, action, judge, label=kind+"_verified")
        intent.update(state="verified" if result["result"] == "PASS" else "unqualified", result=result,
                      response_end_event_count=len(self.runner.replay.events))
        self.save()
        j._require_pass(result)
        return result

    def connect(self, label, phase):
        action = self.driver.semantic_click(label, j._selector("btConnect", text="Connect", clickable=True))
        expected = {"connected": True, "has_alert": phase in (1, 3, 5)}
        if self.evidence_only and label == "connect_phone":
            expected = {"screen": "v1", "connected": True}
        elif phase in (1, 3, 5):
            expected.update(band="ka", frequency="34.850" if phase == 3 else "34.700", counter="1")
        return j._wait_navigation(self.runner, self.driver, action, expected, label=label+"_verified", seconds=60)

    def detach(self):
        if "detach_intent" in self.data:
            raise Incomplete("phone detach was already attempted; it cannot be repeated")
        observed = self.driver.observe("before_phone_detach")
        if (observed["fields"].get("screen") != "v1" or observed["fields"].get("connected") is not True):
            raise Incomplete("phone detach lacks a positive fresh connected V1 screen")
        before = self.driver.device.process_state(j.PACKAGE)
        if (before.get("boot_id") != self.driver.boot_id or type(before.get("returncode")) is not int or before.get("returncode") != 0
                or type(before.get("pid")) is not int or before["pid"] <= 0):
            raise Incomplete("phone detach lacks its same-boot running process")
        intent = {"request_before_ns": time.monotonic_ns(), "before_process": before,
                  "before_ui": observed, "event_count": len(self.runner.replay.events),
                  "state": "intent", "stop_attempts": 1, "launch_attempts": 0,
                  "transition_scope": "ownership transition is unknown from this durable request until stopped verification"}
        self.data["detach_intent"] = intent
        self.save()
        intent["dispatch_before_ns"] = time.monotonic_ns()
        try:
            self.driver.device.force_stop(j.PACKAGE)
        except BaseException as exc:
            intent["stop_error"] = type(exc).__name__+": "+str(exc)
        intent["dispatch_after_ns"] = time.monotonic_ns()
        stopped = self.driver.device.process_state(j.PACKAGE)
        intent.update(stopped_process=stopped, stopped_observed_ns=time.monotonic_ns())
        self.save()
        if (stopped.get("boot_id") != self.driver.boot_id or type(stopped.get("returncode")) is not int or stopped.get("returncode") != 1
                or stopped.get("pid") is not None):
            raise Incomplete("the single phone stop has no same-boot stopped readback")
        intent.update(state="stopped_verified", launch_attempts=1)
        self.save()
        try:
            self.driver.device.launch(j.PACKAGE)
        except BaseException as exc:
            intent["launch_error"] = type(exc).__name__+": "+str(exc)
        launched = self.driver.device.process_state(j.PACKAGE)
        intent["launched_process"] = launched
        self.save()
        if (launched.get("boot_id") != self.driver.boot_id or type(launched.get("returncode")) is not int or launched.get("returncode") != 0
                or type(launched.get("pid")) is not int or launched["pid"] <= 0 or launched["pid"] == before["pid"]):
            raise Incomplete("phone detached Main has no new same-boot owned launch")
        main = self.driver.observe("phone_detached")
        if main["fields"] != {"connected": False, "screen": "main"}:
            raise Incomplete("actual app detach did not return disconnected Main")
        final = self.driver.device.process_state(j.PACKAGE)
        if (final.get("boot_id") != self.driver.boot_id or type(final.get("pid")) is not int
                or final.get("pid") != launched["pid"] or type(final.get("returncode")) is not int or final.get("returncode") != 0):
            raise Incomplete("phone process changed during detached Main verification")
        intent.update(state="verified", main_ui=main, final_process=final, verified_ns=time.monotonic_ns())
        self.save()

    def restore_model(self):
        """One compensating original write, after a fresh clear and fresh UI.

        No uncertain slider is retried. The original qualification window is
        closed before this function and cannot be upgraded by compensation.
        """
        self.data["cleanup_started_ns"] = time.monotonic_ns()
        self.save()
        history = self.current(recovery_only=True)
        if j._same(history["model"], self.original):
            self.data.update(restoration="live_model_verified", restoration_scope="complete source model already original; native final drain pending")
            self.save()
            return
        stimuli = [e for e in self.runner.replay.events if e.get("state") == "stimulus_requested"]
        phase = stimuli[-1].get("expected", {}).get("phase") if stimuli else None
        if phase not in {"external_"+str(n) for n in range(7)}:
            raise Incomplete("owned cleanup lacks an actual current source phase")
        index = int(phase.rsplit("_", 1)[1])
        if index in (1, 3, 5):
            j._wait_phase(self.runner, index+1, advance=True)
            if j._same(self.current(recovery_only=True)["model"], self.original):
                self.data.update(restoration="live_model_verified",
                                 restoration_scope="original model after alert clear; native final drain pending")
                self.save()
                return
        # A new explicit connection is compensation for the known fixture
        # state, not a retry of any preceding Connect/control command.
        observed = self.driver.observe("cleanup_app_state")
        if observed["fields"] == {"connected": False, "screen": "main"}:
            self.connect("cleanup_connect", 6)
            self.open_volume("cleanup_open_volume", recovery_only=True)
        elif observed["fields"].get("screen") == "v1" and observed["fields"].get("connected") is True:
            self.open_volume("cleanup_open_volume", recovery_only=True)
        elif (observed["fields"].get("screen") != "volume" or observed["fields"].get("app_muted") is not False):
            raise Incomplete("cleanup has no positive current Main, V1 screen or unmuted volume panel")
        if self.current(recovery_only=True)["model"]["mainVolume"] != 4:
            self.set_main(4, "restore_original", recovery_only=True)
        self.current(recovery_only=True)
        source_history(self.runner.replay.events, self.original, self.data["intents"], restored=True, recovery_only=True,
                       detach_before_ns=self.data.get("detach_intent",{}).get("request_before_ns"))
        self.data.update(restoration="live_model_verified", restoration_scope="complete source model, canonical current feedback and fresh app panel; saved values model-only; final drain pending")
        self.save()


def run_handoff(runner, original):
    evidence_only = getattr(runner.args, "evidence_only", False)
    if runner.camera is not None or runner.journal is None:
        raise Incomplete("ownership witness requires the existing camera-skipped Runner recovery")
    baseline = runner.journal.value["baseline"]
    if (baseline["device"].get("proxy_ble") is not True or baseline["obd"].get("enabled") is not False
            or baseline["slots"].get("enabled") is not False):
        raise Incomplete("ownership witness requires original proxy-on/OBD-off/AutoPush-off")
    device = AndroidDevice.select(runner.args.android_serial, adb=runner.args.adb,
        observation_backend="observer", observer_apk_sha256=runner.args.android_observer_apk_sha256)
    info, package = device.info(), device.package_info(j.PACKAGE)
    if (info.serial != runner.args.android_serial or (package.version_name, package.version_code) != j.SELECTED_APP_BUILD.get()):
        raise Incomplete("ownership recipe requires the explicitly selected device and supported app tuple")
    j._prepare_awake(runner, device, info, backend="observer", observer_sha256=runner.args.android_observer_apk_sha256)
    directory = Path(runner.directory)/"jbv1"
    directory.mkdir(mode=0o700)
    atomic_json(Path(runner.directory)/j.RECOVERY_FILE, {"schema": 1, "identity": j._identity(runner.expected),
        "package": j.PACKAGE, "serial": info.serial, "adb": runner.args.adb,
        "version_name": package.version_name, "version_code": package.version_code, "boot_id": info.boot_id,
        "observation_backend": "observer", "observer_apk_sha256": runner.args.android_observer_apk_sha256,
        "baseline": {"connected": False, "foreground_activity": j.PACKAGE + "/.MainActivity"},
        "baseline_kind": "explicit_disconnected_Main_return",
        "settings_intents": [], "app_mute_intents": [], "app_mute_baseline": False,
        "app_mute_restoration": "not_needed", "restoration": "required"})
    j.close_returned_main(runner, device, info)
    device.launch(j.PACKAGE)
    initial = j.wait_for_main(device, info.boot_id, runner.directory)
    driver = j.Jbv1Driver(device, directory/"android", session_id="quiet-"+str(time.monotonic_ns()),
        package=j.PACKAGE, read_fields=j.read_v1_fields)
    driver._record(initial, "original_disconnected_main")
    proof = {"schema": 1, "scope": "local fade/real app choice/local fresh baseline; no Apply HTTP, phone audio or latency claim",
             "identity": j._identity(runner.expected), "checks": [], "collection_completed": False}
    runner.plan["jbv1_quiet"] = {"proof_file": "jbv1/quiet-handoff.json"}
    owner, qualification_error = None, None
    try:
        audio = runner.http.request("/api/audio/settings")
        runner.journal.audio_intent(audio, PATCH)
        runner.recovery_write("quiet-audio", "/api/audio/settings", PATCH)
        if runner.http.request("/api/audio/settings") != {**audio, **PATCH}:
            raise Incomplete("owned quiet policy did not read back exactly")
        slots = runner.http.request("/api/autopush/slots")
        slot = slots["activeSlot"]
        if slots["slots"][slot]["alertPersist"] != 0:
            runner.journal.validate_persistence_change(slots, slot)
            runner.journal.persistence_intent(slot, 0)
            runner.set_persistence(slot, slots, 0)
        normal = runner.mode("normal")
        if normal["persist"] != 0 or normal["enabled"] is not False:
            raise Incomplete("quiet witness did not enter zero-persistence/AutoPush-off normal boot")
        runner.replay = ReplaySession(Path(runner.args.replay_executable), directory/"replay", "jbv1",
                                     authored=jbv1_scenario(live_seconds=600))
        atomic_json(runner.replay.out_dir/"detector-state.json", original)
        runner.replay.start()
        proof["initial_idle"] = runner.replay.release_after_idle(3, pump=runner.pump)
        j._wait_phase(runner, 0)
        ads = [e for e in runner.replay.events if e.get("state") == "advertising_state"]
        hidden = ads[-1] if ads else {}
        if not (hidden.get("hiddenAfterSubscribe") is True and hidden.get("advertising") is False
                and hidden.get("hideAfterSubscribeConfigured") is True and hidden.get("displaySubscribed") is True):
            raise Incomplete("upstream fixture was not hidden before any real app connection")
        owner = Handoff(runner, driver, proof, original)
        phase = j._wait_phase(runner, 1, advance=True)
        owner.pair(1, after_ns=phase["accepted_ns"], label="before_phone_local_fade", phase_index=1)
        owner.connect("connect_phone", 1)
        owner.open_volume("open_phone_volume")
        proof["phone_choice"] = owner.set_main(6, "phone_choice")
        choice_end = proof["phone_choice"]["action"]["host_bounds_ns"][1]
        if not evidence_only:
            runner.wait(2)
        owner.pair(6, after_ns=choice_end, label="phone_holds_six", phase_index=1)
        close = driver.semantic_click("close_phone_volume", j._selector("ivClose", clickable=True))
        j._wait_navigation(runner, driver, close, {"screen": "v1"}, label="phone_volume_closed")
        owner.detach()
        for index in (2, 3, 4, 5, 6):
            phase = j._wait_phase(runner, index, advance=True)
            owner.pair(1 if index in (3, 5) else 6, after_ns=phase["accepted_ns"],
                       label="fresh_fade" if index in (3, 5) else "fresh_clear_restore", phase_index=index)
        proof["qualification_closed_ns"] = time.monotonic_ns()
        proof["qualification_end_event_count"] = len(runner.replay.events)
        owner.data["collection_completed"] = True
        proof["collection_completed"] = True
    except BaseException as exc:
        qualification_error = exc
        proof["qualification_error"] = type(exc).__name__+": "+str(exc)
    finally:
        if owner is not None and runner.replay is not None:
            proof.setdefault("qualification_closed_ns", time.monotonic_ns())
            proof.setdefault("qualification_end_event_count", len(runner.replay.events))
            try:
                owner.restore_model()
            except BaseException as exc:
                proof["restoration_error"] = type(exc).__name__+": "+str(exc)
                owner.data["restoration"] = "unverified"
                owner.save()
                proof["collection_completed"] = False
        if runner.replay is not None:
            result = runner.replay.finish(proof["collection_completed"])
            replay = runner.replay
            if result.get("graceful_stop_confirmed") is True:
                runner.replay = None
            proof["source"] = {"artifacts": {name: sha(replay.out_dir/name) for name in
                ("v1replay.log", "behavior_replay_result.json", "detector-state.json", "replay_scenario.json", "launch-intent.json")}}
            model_restored = False
            try:
                source_history(replay.events, original, owner.data["intents"] if owner else [],
                               final=True, restored=True, recovery_only=True)
                if (result.get("graceful_stop_confirmed") is not True
                        or not j._same(json.loads((replay.out_dir/"detector-state.json").read_text()), original)
                        or owner is None or owner.data["restoration"] != "live_model_verified"):
                    raise Incomplete("final drain/persisted original model or live restoration is unverified")
                model_restored = True
            except BaseException as exc:
                proof["final_restoration_error"] = type(exc).__name__+": "+str(exc)
            if owner is not None:
                owner.data["restoration"] = "verified" if model_restored else "unverified"
                owner.save()
            proof["checks"].append({"check": RESTORE, "result": "PASS" if model_restored else "INCOMPLETE",
                "evidence": OWNER, "reason": proof.get("final_restoration_error", "live readback plus final native drain and persisted full original model")})
            if not model_restored:
                proof["collection_completed"] = False
            try:
                history = source_history(replay.events, original, owner.data["intents"] if owner else [],
                                         final=True, restored=True, recovery_only=evidence_only,
                                         detach_before_ns=owner.data.get("detach_intent",{}).get("request_before_ns") if owner else None)
                if (result.get("lifecycle_completed") is not True or result.get("graceful_stop_confirmed") is not True
                        or not j._same(json.loads((replay.out_dir/"detector-state.json").read_text()), original)):
                    raise Incomplete("owned source did not finish complete and persist the original full model")
                proof["source"]["history"] = history
                proof["checks"].append({"check": SOURCE, "result": "PASS"})
            except BaseException as exc:
                proof["checks"].append({"check": SOURCE, "result": "FAIL" if isinstance(exc, BehaviorFailure) else "INCOMPLETE",
                                        "reason": type(exc).__name__+": "+str(exc)})
                proof["collection_completed"] = False
        if not evidence_only:
            proof["checks"].append({"check": CHECK, "result": "PASS" if proof["collection_completed"] else
                "FAIL" if isinstance(qualification_error, BehaviorFailure) or any(c["result"] == "FAIL" for c in proof["checks"]) else "INCOMPLETE",
                "reason": proof.get("qualification_error", proof.get("restoration_error", "actual local/app/local volume witnesses"))})
        proof.update(android_observations=driver.observations, android_actions=driver.actions,
                     android_observation_errors=driver.observation_errors)
        atomic_json(directory/"quiet-handoff.json", proof)
        runner.checks.extend(proof["checks"])
    if qualification_error is not None:
        raise qualification_error
    if not proof["collection_completed"]:
        raise Incomplete("quiet handoff or independent model restoration is incomplete")
    runner.observe_replay_target()
    return []


def slider_receipt(action, directory):
    receipt=action.get('control_receipt') or {}
    if (action.get('input_method')!='semantic_set_progress' or receipt.get('control_action')!='set_progress'
            or receipt.get('target_resource_id')!=j.PACKAGE+':id/sbAlertV1'
            or any(receipt.get(k) is not True for k in ('response_admitted','action_attempted','accepted'))):
        raise Incomplete('Quiet slider lacks an admitted once-only native progress receipt')
    # The production success ActionResult preserves the admitted structured
    # receipt and raw source XML. It does not expose raw instrumentation stdout.
    for key in ('raw_source','raw_control_response'):
        if key not in action:
            if key=='raw_source':
                raise Incomplete('Quiet slider lacks its original source XML')
            continue
        meta=action[key]; name=meta['path']
        if Path(name).name!=name or sha(Path(directory)/name)!=meta['sha256']:
            raise Incomplete('Quiet native input raw source/optional response changed')


def analyze_quiet(directory):
    """Rejoin frozen source and native UI before accepting the source/UI check.

    The camera-skipped Runner dispatch avoids collecting ungraded recordings.
    No physical pixel or sound check is added to this source/UI witness.
    """
    directory=Path(directory)
    proof=json.loads((directory/'jbv1/quiet-handoff.json').read_text())
    owner=json.loads((directory/OWNER).read_text())
    admit_model_copy(directory, owner)
    if proof.get('collection_completed') is not True or owner.get('restoration') != 'verified':
        raise Incomplete('Quiet collection or owned full-model restoration is incomplete')
    replay_dir=directory/'jbv1/replay'
    for name,digest in proof['source']['artifacts'].items():
        if Path(name).name != name or sha(replay_dir/name) != digest:
            raise Incomplete('Quiet immutable source artifact changed')
    result=json.loads((replay_dir/'behavior_replay_result.json').read_text())
    raw=[]
    for line in (replay_dir/'v1replay.log').read_text().splitlines():
        if 'V1REPLAY_EVENT ' in line:
            raw.append(json.loads(line.split('V1REPLAY_EVENT ',1)[1]))
    if not j._same(raw,[{k:v for k,v in e.items() if k!='observerHostMonotonicNs'} for e in result['events']]):
        raise Incomplete('Quiet source result does not rejoin every immutable native log event')
    events=result['events']
    cutoff=proof.get('qualification_end_event_count')
    if type(cutoff) is not int or not 0 < cutoff <= len(events):
        raise Incomplete('Quiet qualification lacks its closed pre-compensation prefix')
    detach=owner.get('detach_intent',{})
    times=[detach.get(k) for k in ('request_before_ns','dispatch_before_ns','dispatch_after_ns','stopped_observed_ns','verified_ns')]
    if (detach.get('state')!='verified' or detach.get('stop_attempts')!=1 or detach.get('launch_attempts')!=1
            or any(type(t) is not int or t<=0 for t in times) or times!=sorted(times)
            or times[-1]>proof['qualification_closed_ns']):
        raise Incomplete('Quiet detach lacks its once-only request/stop/launch/verified Main boundary')
    before,stopped,launched,final=(detach.get(k,{}) for k in ('before_process','stopped_process','launched_process','final_process'))
    if (any(p.get('boot_id')!=owner['boot_id'] or type(p.get('returncode')) is not int for p in (before,stopped,launched,final))
            or before.get('returncode')!=0 or type(before.get('pid')) is not int or before['pid']<=0
            or stopped.get('returncode')!=1 or stopped.get('pid') is not None
            or launched.get('returncode')!=0 or type(launched.get('pid')) is not int or launched['pid']<=0
            or launched['pid']==before['pid'] or final.get('returncode')!=0 or final.get('pid')!=launched['pid']
            or detach.get('main_ui') not in proof['android_observations']
            or detach['main_ui'].get('fields')!={'connected':False,'screen':'main'}):
        raise Incomplete('Quiet detached Main lacks canonical same-boot stopped/new-running process proof')
    source_history(events[:cutoff],owner['original_model'],owner['intents'],detach_before_ns=times[0])
    source_history(events,owner['original_model'],owner['intents'],final=True,restored=True,detach_before_ns=times[0])
    if (result.get('lifecycle_completed') is not True or result.get('graceful_stop_confirmed') is not True
            or not j._same(json.loads((replay_dir/'detector-state.json').read_text()),owner['original_model'])):
        raise Incomplete('Quiet source lifecycle/final persisted original is incomplete')
    for row in proof['android_observations']:
        name=row['ui_xml_path']
        path=directory/'jbv1/android'/name
        if Path(name).name != name or sha(path) != row['ui_xml_sha256']:
            raise Incomplete('Quiet source UI artifact changed')
        ui=SimpleNamespace(nodes=parse_ui(path.read_text()),foreground_activity=row['foreground_activity'])
        if not j._same(j.read_v1_fields(ui),row['fields']):
            raise Incomplete('Quiet app fields no longer reproject from their actual native XML')
    witnesses=proof.get('witnesses',[])
    fixed=list(zip((1,1,2,3,4,5,6),(1,6,6,1,6,1,6)))
    if len(witnesses)!=len(fixed):
        raise Incomplete('Quiet witness does not contain every fixed local/app/local phase')
    phase2=j.accepted_phase(events,2)
    if (phase2 is None or not witnesses[1]['observed_until_ns']<=times[0]
            or not times[-1]<=phase2['request']['requestedHostMonotonicNs']
            or detach.get('before_ui') not in proof['android_observations']):
        raise Incomplete('Quiet detach is not between the held phone choice and the requested clear phase')
    for witness,(phase_index,main) in zip(witnesses,fixed):
        phase=j.accepted_phase(events,phase_index)
        following=j.accepted_phase(events,phase_index+1) if phase_index<6 else None
        if phase is None or witness.get('phase_index')!=phase_index:
            raise Incomplete('Quiet witness does not rejoin its actual accepted source phase')
        if witness['feedback']['event'] not in events or (witness['write'] is not None and witness['write']['event'] not in events):
            raise Incomplete('Quiet volume witness is not bound to actual source events')
        feedback=j.display_feedback([witness['feedback']['event']],after_ns=1,before_ns=2**63-1)
        if (len(feedback)!=1 or feedback[0]['main_volume']!=main or feedback[0]['mute_volume']!=0
                or feedback[0]['muted'] is not False or not j._same(feedback[0],witness['feedback'])):
            raise Incomplete('Quiet feedback values differ from the actual checksum-valid packet')
        stamp=feedback[0]['event']['hostMonotonicNs']
        if (type(witness.get('observed_until_ns')) is not int or type(witness.get('start_ns')) is not int
                or not phase['accepted_ns']<=witness['start_ns']<=stamp<=witness['observed_until_ns']<=proof['qualification_closed_ns']
                or (following is not None and stamp>=following['request']['requestedHostMonotonicNs'])):
            raise Incomplete('Quiet witness is outside its actual source phase or closed collection window')
        model=[e['modelState'] for e in events[:cutoff] if e.get('state')=='detector_command'
               and e['hostMonotonicNs']<=witness['observed_until_ns']]
        if not model or model[-1]['mainVolume']!=main or not j._same(model[-1],witness['model']):
            raise Incomplete('Quiet witness model is not the actual complete callback state at that read')
        if main==1 and (witness['write'] is None or witness['write']['event']['hostMonotonicNs']>stamp
                       or witness['write']['event']['hostMonotonicNs']<phase['accepted_ns']):
            raise Incomplete('Quiet local fade lacks a wholly post-phase actual write and feedback')
    connected=[a for a in proof['android_actions'] if a.get('kind')=='connect_phone']
    if len(connected)!=1 or witnesses[0]['observed_until_ns']>connected[0]['host_bounds_ns'][0]:
        raise Incomplete('Initial local fade was not closed before the one real-phone connection input')
    for intent in owner['intents']:
        if intent['state'] != 'verified':
            raise Incomplete('Quiet input receipt/readback remains uncertain')
        end=intent['response_end_event_count']
        if type(end) is not int or not 0 < end <= len(events):
            raise Incomplete('Quiet slider lacks a closed response event prefix')
        action=intent['action']
        if action not in proof['android_actions']:
            raise Incomplete('Quiet slider action does not rejoin the original Driver record')
        slider_receipt(action,directory/'jbv1/android')
        result=grade_volume_round_trip(intent['before_ui'],action,events[:end],proof['android_observations'],
            channel='main',value=intent['target'],before_model=intent['before_model'],save=False,
            require_volume_query=False,require_saved_readback=False,deadline_ns=intent['deadline_ns'])
        j._require_pass(result)
    return []



def load_detector_model(value, *, expected_sha256=None):
    """Require an explicit controlled two-slot L/7F/four-zero fixture."""
    from jbv1_profiles import load_detector_model as load_model

    supplied = load_model(value, expected_sha256=expected_sha256)
    model = supplied["model"]
    if (model["v1Version"] != "4.1038"
            or len(model["sweepDefinitions"]) != 2
            or [model[key] for key in ("mainVolume", "mutedVolume", "savedMainVolume", "savedMutedVolume")] != [4, 0, 4, 0]):
        raise ValueError("quiet handoff requires an explicit V4.1038 two-slot L/7F model with current/saved four-zero")
    return supplied


def assert_restored(runner):
    """An unverified local-volume owner must remain live before app shutdown."""
    path = Path(runner.directory) / OWNER
    if not path.exists():
        return "not_needed"
    data = json.loads(path.read_bytes())
    if (data.get("schema") != 1 or data.get("identity") != j._identity(runner.expected)
            or data.get("restoration") != "verified"):
        raise Incomplete("quiet source model remains unverified before the default app stop")
    return "verified"


def admit_model_copy(directory, owner):
    """Rejoin the selected input without requiring its original host path."""
    directory = Path(directory)
    plan = json.loads((directory / "observations.json").read_bytes())
    source = plan.get("quiet_detector_model", {})
    for key, digest_key in (("copied_input_path", "copied_input_sha256"),
                            ("selected_model_path", "selected_model_sha256")):
        name = source.get(key)
        if not isinstance(name, str) or Path(name).name != name:
            raise Incomplete("quiet model copy has an unsupported source path")
        path = directory / name
        if path.is_symlink() or not path.is_file() or sha(path) != source.get(digest_key):
            raise Incomplete("quiet immutable model copy changed")
    if source.get("sha256") != source["copied_input_sha256"]:
        raise Incomplete("quiet copied input is not the originally admitted model")
    try:
        supplied = load_detector_model(directory / source["copied_input_path"],
            expected_sha256=source["copied_input_sha256"])
    except (ValueError, OSError) as exc:
        raise Incomplete(str(exc)) from exc
    canonical = json.loads((directory / source["selected_model_path"]).read_bytes())
    if not j._same(canonical, supplied["model"]) or not j._same(canonical, owner.get("original_model")):
        raise Incomplete("quiet actual owner and canonical input copies differ")
    return canonical


def run_quiet(runner):
    """Collect and rejoin the bounded case using the shared preserving Runner."""
    try:
        supplied = load_detector_model(runner.args.detector_model,
            expected_sha256=getattr(runner.args, "detector_model_sha256", None))
    except (ValueError, OSError) as exc:
        raise Incomplete(str(exc)) from exc
    source = supplied["source"]
    raw = Path(source["path"]).read_bytes()
    if hashlib.sha256(raw).hexdigest() != source["sha256"]:
        raise Incomplete("quiet detector model changed before its immutable copy")
    copied = Path(runner.directory) / "jbv1-quiet-model-input.json"
    with copied.open("xb") as stream:
        stream.write(raw)
    copied.chmod(0o600)
    source["copied_input_path"] = copied.name
    source["copied_input_sha256"] = sha(copied)
    model_path = Path(runner.directory) / "jbv1-quiet-original-model.json"
    atomic_json(model_path, supplied["model"])
    source["selected_model_path"] = model_path.name
    source["selected_model_sha256"] = sha(model_path)
    runner.plan["quiet_detector_model"] = deepcopy(source)
    atomic_json(Path(runner.directory) / "observations.json", runner.plan)
    run_handoff(runner, deepcopy(supplied["model"]))
    if not getattr(runner.args, "evidence_only", False):
        analyze_quiet(runner.directory)
    return []
