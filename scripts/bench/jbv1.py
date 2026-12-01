"""Real-app observations and end-to-end checks for the preserving behavior bench.

The caller owns the existing DUT lease, replay, camera and recovery journal.
Android actions are recorded once; only independent app observations and returned
detector packets can establish their results. Host bounds are retained as bounds,
never promoted to an Android frame timestamp or physical BLE receipt.
"""
from __future__ import annotations

from copy import deepcopy
from functools import lru_cache
import hashlib
import json
from pathlib import Path
import re
import time

from behavior_state import BehaviorFailure, Incomplete, atomic_json

CHECKS = ("jbv1_connection", "jbv1_alert", "jbv1_mute_on", "jbv1_mute_off", "jbv1_clear",
          "jbv1_reconnect", "jbv1_setting_readback", "jbv1_visual", "jbv1_topology", "jbv1_android_restoration")
PACKAGE = "com.johnboysoftware.jbv1"
SUPPORTED_VERSION = "2026.11.04"
RECOVERY_FILE = "jbv1-android-recovery.json"
AWAKE_FILE = "jbv1-android-awake.json"


def _selector(resource_id, **attributes):
    from android import Selector
    attributes.setdefault("visible", True)
    return Selector(package=PACKAGE, resource_id=PACKAGE + ":id/" + resource_id, **attributes)


def _disconnected_main(snapshot):
    """Admit the actual app's explicit disconnected control, not its absence."""
    return (snapshot.foreground_activity == PACKAGE + "/.MainActivity"
            and len([node for node in snapshot.nodes if _selector("btConnect", text="Connect").matches(node)]) == 1)


def _identity(value):
    return {key: value.get(key) for key in ("git", "image")}


def read_v1_fields(snapshot):
    """Read the supported app's actual semantic alert fields.

    Direction and audio icons are canvases in this app version. Their absence
    from this projection is deliberate; a command or expected value must not
    manufacture an app observation for them.
    """
    def text(resource_id):
        matches = [node for node in snapshot.nodes if _selector(resource_id).matches(node)]
        if len(matches) > 1:
            raise Incomplete("JBV1 semantic field is ambiguous: " + resource_id)
        return matches[0].text if matches else None
    if _disconnected_main(snapshot):
        return {"connected": False, "screen": "main"}
    if snapshot.foreground_activity != PACKAGE + "/.V1Screen":
        return {"screen": "other"}
    fields = {"screen": "v1"}
    current_volume, mute_volume = text("tvAlertV1"), text("tvAlertV1Muted")
    if (current_volume is not None and mute_volume is not None
            and re.fullmatch(r"[0-9]", current_volume) and re.fullmatch(r"[0-9]", mute_volume)):
        sound = [node for node in snapshot.nodes if _selector("ivSound", clickable=True).matches(node)]
        close = [node for node in snapshot.nodes if _selector("ivClose", clickable=True).matches(node)]
        if len(sound) == len(close) == 1:
            label = text("tvAutoVolumeMode")
            if label in (None, "APP MUTED"):
                fields.update(screen="volume", main_volume=int(current_volume), mute_volume=int(mute_volume),
                              app_muted=label == "APP MUTED")
        return fields
    version, device = text("tvJBV1info"), text("tvV1C")
    if version and version.startswith(SUPPORTED_VERSION + " ") and device == "GN2":
        fields.update(connected=True, device_generation=device, app_info=version)
    status, secondary = text("tvStatus"), text("tvStatus2")
    # This installed app exposes its drawn lowercase logic glyph as '&' in
    # accessibility text. Retain that original as well as the protocol name.
    modes = {name: name for name in ("A", "l", "L", "C", "u", "U")}
    modes["&"] = "l"
    if secondary in modes:
        fields.update(mode=modes[secondary], mode_text=secondary)
    elif status in modes:
        fields.update(mode=modes[status], mode_text=status)
    frequency, band = text("tvPriorityFrequency"), text("tvPriorityBand")
    band_names = {"X band": "x", "K band": "k", "Ka band": "ka", "Ku band": "ku", "Laser": "laser"}
    if frequency is not None and re.fullmatch(r"\d{2}\.\d{3}", frequency) and band in band_names:
        fields.update(has_alert=True, frequency=frequency, band=band_names[band])
        if status and re.fullmatch(r"[1-9][0-9]?", status):
            fields["counter"] = status
    else:
        # A locked-out/muted table row can remain visible without a priority
        # header. Its count/status2 still describes an alert, not an idle mode.
        rows = [node.text for node in snapshot.nodes if _selector("tvFreq").matches(node) and node.text]
        positive_count = bool(status and re.fullmatch(r"[1-9][0-9]?", status))
        if rows or positive_count:
            fields.update(has_alert=True, table_frequencies=rows)
            if positive_count:
                fields["counter"] = status
        elif (frequency is None and band is None and status in modes and secondary is None
              and not any(_selector("tvMuted").matches(node) for node in snapshot.nodes)):
            fields["has_alert"] = False
    return fields


def _restore_app(runner, path):
    """Return the explicitly admitted disconnected app without changing data.

    Runs before independent DUT recovery, including after interrupted setup.
    Only this slice's observed connection/foreground state is restored. Any
    later slice that mutates app preferences must supply its own owned-field
    recovery before it may reuse this method.
    """
    from android import AndroidDevice

    saved = _load(path)
    if (saved.get("schema") != 1 or saved.get("package") != PACKAGE
            or _identity(saved.get("identity", {})) != _identity(runner.expected)
            or saved.get("baseline", {}).get("connected") is not False
            or saved.get("baseline", {}).get("foreground_activity") != PACKAGE + "/.MainActivity"
            or saved.get("settings_intents") != []):
        raise Incomplete("JBV1 recovery does not name this supported unmodified disconnected baseline")
    observation = ({"observation_backend": saved["observation_backend"],
                    "observer_apk_sha256": saved.get("observer_apk_sha256")}
                   if "observation_backend" in saved else {})
    device = AndroidDevice.select(saved["serial"], adb=saved["adb"], **observation)
    package = device.package_info(PACKAGE)
    if package.version_name != saved["version_name"] or package.version_code != saved["version_code"]:
        raise Incomplete("JBV1 version changed before Android restoration")
    # A force-stop cancels an in-flight Connect and any retained BLE service.
    # Launching then rereading the explicit Connect control independently
    # establishes the same original disconnected Main screen.
    device.force_stop(PACKAGE)
    device.launch(PACKAGE)
    snapshot = device.snapshot()
    raw = snapshot.raw_xml.encode()
    evidence = Path(runner.directory) / "jbv1" / f"android-restored-{time.monotonic_ns()}.xml"
    with evidence.open("xb") as stream:
        stream.write(raw)
    evidence.chmod(0o600)
    if not _disconnected_main(snapshot):
        atomic_json(path, {**saved, "restoration": "unverified", "stage": "restoration_readback_failed"})
        raise Incomplete("JBV1 restoration did not recover the original disconnected Main screen")
    app_mute_verified = (not saved.get("app_mute_intents") or saved.get("app_mute_restoration") == "verified")
    saved.update(restoration="verified" if app_mute_verified else "unverified", stage="restored",
                 restored_ui_sha256=hashlib.sha256(raw).hexdigest(),
                 restored_ui_path=str(evidence.relative_to(runner.directory)),
                 restored_host_bounds_ns=[snapshot.host_start_ns, snapshot.host_end_ns],
                 restored_boot_id=snapshot.boot_id)
    atomic_json(path, saved)
    if not app_mute_verified:
        raise Incomplete("JBV1 connection was restored but its owned APP MUTED state remains unverified")
    if not any(check.get("check") == "jbv1_android_restoration" for check in runner.checks):
        runner.checks.append({"check": "jbv1_android_restoration", "result": "PASS",
                              "scope": "original disconnected Main screen; no app preferences were changed",
                              "evidence": str(evidence.relative_to(runner.directory))})
    return "verified"


def _prepare_awake(runner, device, info, *, backend, observer_sha256):
    """Durably own the one screen-timeout value before any Android mutation."""
    path = Path(runner.directory)/AWAKE_FILE
    original = device.screen_timeout_ms()
    if type(original) is not int or not 0 <= original <= 2_147_483_647:
        raise Incomplete("original Android screen timeout cannot be restored by this bounded adapter")
    saved = {"schema": 1, "identity": _identity(runner.expected), "serial": info.serial,
             "adb": runner.args.adb or "adb", "observation_backend": backend,
             "observer_apk_sha256": observer_sha256, "boot_id": info.boot_id,
             "original_timeout_ms": original, "intended_timeout_ms": max(original, 1_800_000),
             "restoration": "required", "stage": "timeout_intent_recorded"}
    if path.exists():
        raise Incomplete("Android screen-timeout ownership record already exists")
    atomic_json(path, saved)
    if original != saved["intended_timeout_ms"]:
        try:
            device.set_screen_timeout_ms(saved["intended_timeout_ms"])
        except Exception as exc:
            # A lost write reply is resolved by a read; never repeat the input.
            saved["write_error"] = type(exc).__name__
        actual = device.screen_timeout_ms()
        saved["timeout_readback_ms"] = actual
        atomic_json(path, saved)
        if actual != saved["intended_timeout_ms"]:
            raise Incomplete("owned Android screen timeout did not match its independent readback")
    device.wake()
    atomic_json(path, {**saved, "stage": "awake_and_timeout_verified"})


def _restore_awake(runner, path):
    from android import AndroidDevice

    saved = _load(path)
    if (saved.get("schema") != 1 or _identity(saved.get("identity", {})) != _identity(runner.expected)
            or type(saved.get("original_timeout_ms")) is not int
            or not 0 <= saved["original_timeout_ms"] <= 2_147_483_647
            or saved.get("intended_timeout_ms") != max(saved["original_timeout_ms"], 1_800_000)):
        raise Incomplete("Android screen-timeout recovery record is invalid for this run")
    device = AndroidDevice.select(saved["serial"], adb=saved["adb"],
        observation_backend=saved["observation_backend"], observer_apk_sha256=saved.get("observer_apk_sha256"))
    current = device.screen_timeout_ms()
    if current not in (saved["original_timeout_ms"], saved["intended_timeout_ms"]):
        raise Incomplete("Android screen timeout has an unowned value; refusing overwrite")
    if current != saved["original_timeout_ms"]:
        try:
            device.set_screen_timeout_ms(saved["original_timeout_ms"])
        except Exception as exc:
            saved["restore_write_error"] = type(exc).__name__
    actual = device.screen_timeout_ms()
    saved.update(restored_timeout_ms=actual,
                 restoration="verified" if actual == saved["original_timeout_ms"] else "unverified")
    atomic_json(path, saved)
    if saved["restoration"] != "verified":
        raise Incomplete("original Android screen timeout could not be verified")
    return "verified"


def restore_android(runner):
    """Restore app and screen-timeout owners independently, even after setup fails."""
    results, errors = {}, []
    for name, filename, restore in (("app", RECOVERY_FILE, _restore_app), ("screen timeout", AWAKE_FILE, _restore_awake)):
        path = Path(runner.directory)/filename
        if not path.exists():
            continue
        try:
            results[name] = restore(runner, path)
        except BaseException as exc:
            errors.append(f"{name}: {type(exc).__name__}: {exc}")
    if errors:
        raise Incomplete("; ".join(errors))
    return "verified" if results else "not_needed"


def _bounds(value):
    return (isinstance(value, (list, tuple)) and len(value) == 2
            and all(type(item) is int and item > 0 for item in value)
            and value[0] <= value[1])


def _same(actual, expected):
    return type(actual) is type(expected) and actual == expected


def _event_time(event):
    # Older owner-transition events have no callback timestamp; their log
    # observer time can conservatively invalidate a run, never prove latency.
    return event.get("hostMonotonicNs", event.get("observerHostMonotonicNs"))


def _transport_retired(events, start_ns, end_ns):
    current = [event for event in events if type(_event_time(event)) is int
               and start_ns <= _event_time(event) <= end_ns]
    generations = {event["transportGeneration"] for event in current
                   if event.get("state") == "detector_command" and type(event.get("transportGeneration")) is int}
    return (len(generations) > 1 or any(event.get("state") == "session_transport" and event.get("active") is False
                                      for event in current))


def observation_record(snapshot, *, session_id, source_id, fields, field_errors=None):
    """Bind independently extracted values to the original Android UI capture."""
    bounds = [snapshot.host_start_ns, snapshot.host_end_ns]
    if (not _bounds(bounds) or not isinstance(session_id, str) or not session_id
            or not isinstance(source_id, str) or not source_id or not isinstance(fields, dict)
            or not snapshot.boot_id or not snapshot.foreground_activity):
        raise Incomplete("JBV1 observation lacks its capture/session identity")
    raw = snapshot.raw_xml.encode() if isinstance(snapshot.raw_xml, str) else snapshot.raw_xml
    return {"schema_version": 1, "session_id": session_id, "source_id": source_id,
            "boot_id": snapshot.boot_id, "foreground_activity": snapshot.foreground_activity,
            "package": snapshot.foreground_activity.split("/", 1)[0],
            "host_bounds_ns": bounds,
            "device_uptime_bounds_s": [snapshot.device_uptime_before_s, snapshot.device_uptime_after_s],
            "device_observation_bounds_ns": [getattr(snapshot, "device_observation_start_ns", None),
                                              getattr(snapshot, "device_observation_end_ns", None)],
            "observation_backend": getattr(snapshot, "observation_backend", "uiautomator"),
            "observer_apk_sha256": getattr(snapshot, "observer_apk_sha256", None),
            "observer_protocol": getattr(snapshot, "observer_protocol", None),
            "observer_version": getattr(snapshot, "observer_version", None),
            "observation_retries": deepcopy(list(getattr(snapshot, "observation_retries", ()))),
            "ui_xml_sha256": hashlib.sha256(raw).hexdigest(),
            "fields": deepcopy(fields), "field_errors": deepcopy(field_errors or {})}


class Jbv1Driver:
    """Record real Android captures/actions inside an already admitted run.

    App-specific extraction belongs to ``read_fields(snapshot)``. It must read
    UI/pixel evidence and return actual values; it never receives expectations.
    The Android adapter freshly resolves selectors before each tap.
    """
    def __init__(self, device, directory, *, session_id, package, read_fields):
        self.device, self.directory = device, Path(directory)
        if (not session_id or not re.fullmatch(r"[A-Za-z0-9_.]+", package)
                or any((path / ".git").exists() for path in (self.directory, *self.directory.parents))):
            raise Incomplete("JBV1 captures require an app identity and private run destination")
        self.directory.mkdir(mode=0o700, parents=True, exist_ok=False)
        self.session_id, self.package, self.read_fields = session_id, package, read_fields
        self.boot_id = None
        self.observations, self.actions, self.observation_errors, self.wait_results = [], [], [], []

    def _record(self, snapshot, label):
        if self.boot_id is None:
            self.boot_id = snapshot.boot_id
        if snapshot.boot_id != self.boot_id:
            raise Incomplete("Android reboot retired the admitted JBV1 session")
        if not snapshot.foreground_activity.startswith(self.package + "/"):
            raise Incomplete("JBV1 is not the foreground app")
        number = len(self.observations) + 1
        source = f"ui-{number:05d}"
        fields = self.read_fields(snapshot)
        record = observation_record(snapshot, session_id=self.session_id,
                                    source_id=source, fields=fields)
        record["label"] = label
        raw = snapshot.raw_xml.encode() if isinstance(snapshot.raw_xml, str) else snapshot.raw_xml
        path = self.directory / (source + ".xml")
        with path.open("xb") as stream:
            stream.write(raw)
        path.chmod(0o600)
        record["ui_xml_path"] = path.name
        atomic_json(self.directory / (source + ".json"), record)
        self.observations.append(record)
        return record

    def observe(self, label, *, deadline_ns=None):
        snapshot = (self.device.snapshot(deadline_ns=deadline_ns) if deadline_ns is not None
                    else self.device.snapshot())
        return self._record(snapshot, label)

    def tap(self, label, selector, *, value=None):
        """Send one actual input and retain its independently resolved source UI."""
        if getattr(selector, "package", None) != self.package:
            raise Incomplete("JBV1 actions require an exact package-qualified selector")
        return self._record_action(label, self.device.tap(selector), value)

    def long_press(self, label, selector, *, value=None):
        if getattr(selector, "package", None) != self.package:
            raise Incomplete("JBV1 actions require an exact package-qualified selector")
        return self._record_action(label, self.device.long_press(selector, duration_ms=900), value)

    def semantic_click(self, label, selector, *, value=None):
        return self._semantic_control(label, selector, value, "semantic_click")

    def semantic_long_click(self, label, selector, *, value=None):
        return self._semantic_control(label, selector, value, "semantic_long_click")

    def _semantic_control(self, label, selector, value, input_method):
        if getattr(selector, "package", None) != self.package:
            raise Incomplete("JBV1 actions require an exact package-qualified selector")
        if getattr(self.device, "observation_backend", None) != "observer":
            raise Incomplete("JBV1 semantic control requires the explicit observer backend")
        try:
            action = getattr(self.device, input_method)(selector)
        except Exception as exc:
            if getattr(exc, "control_receipt", None) is not None:
                # A controller may already have attempted input before a reply
                # is lost or rejected. The same owner saves success and error
                # attempts before optional semantic interpretation.
                self._record_action(label, exc, value, input_method=input_method, control_error=True)
            raise
        record = self._record_action(label, action, value)
        receipt = record["control_receipt"] or {}
        if (record["input_method"] != input_method or receipt.get("response_admitted") is not True
                or receipt.get("action_attempted") is not True or receipt.get("accepted") is not True):
            raise Incomplete("JBV1 semantic input lacks an admitted, attempted and accepted controller receipt")
        return record

    def _record_action(self, label, action, value, *, input_method=None, control_error=False):
        snapshot, node = getattr(action, "snapshot", None), getattr(action, "node", None)
        bounds = [getattr(action, "host_start_ns", None), getattr(action, "host_end_ns", None)]
        record = {"schema_version": 1, "session_id": self.session_id,
                  "boot_id": snapshot.boot_id if snapshot else self.boot_id, "kind": label, "value": value,
                  "host_bounds_ns": bounds, "source_id": None,
                  "pre_input_observation_retries": list(getattr(action, "observation_retries", ())),
                  "input_method": input_method or getattr(action, "input_method", "adb_gesture"),
                  "control_receipt": (dict(action.control_receipt)
                                      if getattr(action, "control_receipt", None) is not None else None),
                  "target": {"resource_id": node.resource_id,
                             "text": node.text, "content_desc": node.content_desc,
                             "bounds": list(node.bounds)} if node else None}
        if control_error:
            record.update(outcome="error", error_code=getattr(action, "code", type(action).__name__))
        path = self.directory / f"action-{len(self.actions)+1:05d}.json"
        # Input may already have been delivered. Its receipt must survive a
        # later failure to interpret the independent pre-input UI capture.
        atomic_json(path, record)
        self.actions.append(record)
        def save_raw(raw, suffix):
            encoded = raw.encode() if isinstance(raw, str) else raw
            raw_path = path.with_name(path.stem+suffix)
            with raw_path.open("xb") as stream:
                stream.write(encoded)
            raw_path.chmod(0o600)
            return {"path": raw_path.name, "size_bytes": len(encoded),
                    "sha256": hashlib.sha256(encoded).hexdigest()}
        if snapshot is not None:
            record["raw_source"] = {**save_raw(snapshot.raw_xml, "-source.xml"),
                "host_bounds_ns": [snapshot.host_start_ns, snapshot.host_end_ns],
                "boot_id": snapshot.boot_id, "foreground_activity": snapshot.foreground_activity}
        raw_response = getattr(action, "raw_control_response", None)
        if raw_response is not None:
            record["raw_control_response"] = save_raw(raw_response, "-response.txt")
        # Both the original baseline and controller response are durable before
        # read_fields runs, including when a failed input reply is propagated.
        atomic_json(path, record)
        try:
            if snapshot is None:
                raise Incomplete("Android action has no independent pre-input capture")
            source = self._record(snapshot, "before_" + label)
            record["source_id"] = source["source_id"]
            if not _bounds(bounds) or bounds[0] < source["host_bounds_ns"][0]:
                raise Incomplete("Android action has invalid observation bounds")
        except Exception as exc:
            record["source_capture_error"] = type(exc).__name__
            atomic_json(path, record)
            if not control_error:
                raise
        atomic_json(path, record)
        return record


def _admit(records, *, session_id, boot_id, package):
    """Reject reused, reordered, unbound or cross-session observations."""
    seen, previous = set(), 0
    for row in records:
        if not isinstance(row, dict):
            return "Android observation is not an evidence object"
        bounds, source = row.get("host_bounds_ns"), row.get("source_id")
        if (row.get("session_id") != session_id or row.get("boot_id") != boot_id
                or row.get("package") != package
                or not isinstance(row.get("foreground_activity"), str)
                or not row["foreground_activity"].startswith(package + "/")
                or not isinstance(source, str) or not source or source in seen
                or not _bounds(bounds) or bounds[0] < previous
                or not isinstance(row.get("fields"), dict)
                or not isinstance(row.get("field_errors", {}), dict)
                or not re.fullmatch(r"[0-9a-f]{64}", row.get("ui_xml_sha256", ""))):
            return "Android observations are stale, unordered or from another session"
        seen.add(source)
        previous = bounds[1]
    return None


def grade_state(records, expected, *, session_id, boot_id, package, start_ns, deadline_ns,
                check="jbv1_state", observed_until_ns=None):
    """Require fresh complete app evidence inside a declared response window.

    No stability sleep is introduced. The first matching capture is retained,
    with its entire request/return interval. Missing/overlapping evidence cannot
    establish a missed short response. A complete wrong readback after observing
    the whole window establishes failure.
    """
    report = {"check": check, "result": "INCOMPLETE", "expected": deepcopy(expected),
              "window_ns": [start_ns, deadline_ns], "timing_scope": "host-bounded app observation"}
    if (not isinstance(expected, dict) or not expected or not _bounds([start_ns, deadline_ns])):
        raise ValueError("JBV1 checks need expected fields and a bounded positive response window")
    problem = _admit(records, session_id=session_id, boot_id=boot_id, package=package)
    if problem:
        return {**report, "reason": problem}
    eligible = [row for row in records
                if row["host_bounds_ns"][0] >= start_ns and row["host_bounds_ns"][1] <= deadline_ns]
    complete = [row for row in eligible if expected.keys() <= row["fields"].keys()
                and not expected.keys() & row.get("field_errors", {}).keys()]
    matches = [row for row in complete
               if all(_same(row["fields"][key], value) for key, value in expected.items())]
    if matches:
        first = matches[0]
        return {**report, "result": "PASS", "witness": first,
                "response_bounds_ms": [(value-start_ns)/1e6 for value in first["host_bounds_ns"]]}
    report["observed_sources"] = [row["source_id"] for row in eligible]
    report["wrong_complete_observations"] = complete
    if complete and type(observed_until_ns) is int and observed_until_ns >= deadline_ns:
        return {**report, "result": "FAIL", "reason": "complete app observations never matched the requested state"}
    return {**report, "reason": "no complete fresh matching app observation within the response window"}


def display_feedback(events, *, after_ns, before_ns):
    """Decode returned checksum-valid display packets, independently of UI state."""
    result = []
    for event in events:
        now = event.get("hostMonotonicNs")
        if (event.get("state") != "notification_accepted" or event.get("characteristic") != "B2CE"
                or type(now) is not int or not after_ns <= now <= before_ns):
            continue
        try:
            raw = bytes.fromhex(event.get("payloadHex", ""))
        except (TypeError, ValueError):
            continue
        if (len(raw) == 15 and raw[:5] == bytes.fromhex("AAD8EA3109")
                and raw[-1] == 0xAB and raw[-2] == sum(raw[:-2]) % 256):
            result.append({"event": event, "muted": bool(raw[10] & 1),
                           "main_volume": raw[12] >> 4, "mute_volume": raw[12] & 15})
    return result


def grade_mute_round_trip(before, action, events, after, *, muted, deadline_ns, observed_until_ns=None):
    """Join one app action, received detector command, feedback and fresh app UI."""
    check = "jbv1_mute_on" if muted else "jbv1_mute_off"
    base = {"check": check, "result": "INCOMPLETE", "action": action,
            "no_physical_ble_receipt_claim": True}
    if type(muted) is not bool or not _bounds(action.get("host_bounds_ns")):
        raise ValueError("mute round trip needs a boolean target and bounded action")
    session, boot, package = before.get("session_id"), before.get("boot_id"), before.get("package")
    if (not session or not boot or action.get("session_id") != session or action.get("boot_id") != boot
            or not isinstance(package, str) or not package
            or _admit([before], session_id=session, boot_id=boot, package=package)
            or action.get("kind") != "mute" or action.get("value") is not muted
            or before.get("fields", {}).get("muted") is not (not muted)
            or not _bounds(before.get("host_bounds_ns"))
            or before["host_bounds_ns"][1] > action["host_bounds_ns"][0]):
        return {**base, "reason": "mute action lacks a fresh opposite-state baseline in this session"}
    start = action["host_bounds_ns"][0]
    if _transport_retired(events, start, deadline_ns):
        return {**base, "reason": "detector transport retired during the mute round trip"}
    commands = [row for row in events if row.get("state") == "dut_mute_command"
                and type(row.get("hostMonotonicNs")) is int
                and start <= row["hostMonotonicNs"] <= deadline_ns]
    base["received_commands"] = commands
    if any(row.get("muted") is not muted for row in commands):
        return {**base, "result": "FAIL", "reason": "detector received a contradictory mute command"}
    if not commands:
        return {**base, "reason": "no actual detector mute-command callback in the action window"}
    feedback = display_feedback(events, after_ns=commands[0]["hostMonotonicNs"], before_ns=deadline_ns)
    base["returned_display_feedback"] = feedback
    confirmed = [row for row in feedback if row["muted"] is muted]
    if not confirmed:
        return {**base, "reason": "no checksum-valid returned display packet confirms the command"}
    app = grade_state(after, {"muted": muted}, session_id=session, boot_id=boot, package=package,
                      start_ns=max(action["host_bounds_ns"][1], confirmed[0]["event"]["hostMonotonicNs"]),
                      deadline_ns=deadline_ns, check=check, observed_until_ns=observed_until_ns)
    return {**base, "result": app["result"], "app_readback": app,
            "reason": app.get("reason", "actual command, returned feedback and fresh app state agree")}


def grade_setting_readback(before, action, after, expected, *, deadline_ns, observed_until_ns=None):
    """Require a real settings change followed by independent complete readback."""
    base = {"check": "jbv1_setting_readback", "result": "INCOMPLETE", "action": action}
    if not isinstance(expected, dict) or not expected:
        raise ValueError("setting readback needs an explicit field projection")
    if (not _bounds(action.get("host_bounds_ns")) or not _bounds(before.get("host_bounds_ns"))
            or not before.get("package")
            or _admit([before], session_id=before.get("session_id"), boot_id=before.get("boot_id"),
                      package=before.get("package"))
            or before["host_bounds_ns"][1] > action["host_bounds_ns"][0]
            or any(action.get(key) != before.get(key) for key in ("session_id", "boot_id"))
            or not expected.keys() <= before.get("fields", {}).keys()
            or not any(not _same(before["fields"][key], value) for key, value in expected.items())):
        return {**base, "reason": "settings action lacks a complete changed baseline in this session"}
    readback = grade_state(after, expected, session_id=before["session_id"], boot_id=before["boot_id"],
                           package=before["package"],
                           start_ns=action["host_bounds_ns"][1], deadline_ns=deadline_ns,
                           check=base["check"], observed_until_ns=observed_until_ns)
    return {**base, "result": readback["result"], "readback": readback,
            "reason": readback.get("reason", "fresh settings readback matches the submitted change")}


def grade_detector_mode(before, action, events, after, *, mode, deadline_ns, observed_until_ns=None):
    """Join a real app mode gesture to its upstream write and returned mode.

    The V1 protocol reports current mode in infDisplayData, including during
    live alerts. Its aux1 mode bits are the independent readback, followed by a
    fresh semantic app observation. No nonexistent dedicated mode-read request
    is invented.
    """
    modes = {"A": (1, 0x77, 0x04), "l": (2, 0x18, 0x08), "L": (3, 0x38, 0x0C)}
    base = {"check": "jbv1_setting_readback", "result": "INCOMPLETE", "action": action}
    if mode not in modes or not _bounds(action.get("host_bounds_ns")):
        raise ValueError("mode transaction needs a supported mode and bounded gesture")
    if (before.get("fields", {}).get("mode") not in modes or before["fields"]["mode"] == mode
            or any(before.get(key) != action.get(key) for key in ("session_id", "boot_id"))):
        return {**base, "reason": "mode gesture lacks a changed same-session semantic baseline"}
    start = action["host_bounds_ns"][0]
    if _transport_retired(events, start, deadline_ns):
        return {**base, "reason": "detector transport retired during the mode round trip"}
    writes = [event for event in events if event.get("state") == "detector_command"
              and event.get("commandID") == 0x36 and type(event.get("hostMonotonicNs")) is int
              and start <= event["hostMonotonicNs"] <= deadline_ns]
    if not writes:
        return {**base, "reason": "mode gesture has no actual upstream mode command"}
    write = writes[-1]
    base["upstream_write"] = write
    command_value, glyph, bits = modes[mode]
    if (write.get("accepted") is not True or write.get("payloadHex") != f"{command_value:02X}"
            or write.get("modelState", {}).get("mode") != glyph):
        return {**base, "result": "FAIL", "reason": "upstream detector rejected or applied the wrong mode"}
    feedback = display_feedback(events, after_ns=write["hostMonotonicNs"], before_ns=deadline_ns)
    feedback = [row for row in feedback if bytes.fromhex(row["event"]["payloadHex"])[11] & 0x0C == bits]
    if not feedback:
        return {**base, "reason": "mode command has no returned checksum-valid display mode readback"}
    base["returned_mode_feedback"] = feedback[0]
    fresh_after = [row for row in after if _bounds(row.get("host_bounds_ns"))
                   and row["host_bounds_ns"][0] >= feedback[0]["event"]["hostMonotonicNs"]]
    readback = grade_setting_readback(before, action, fresh_after, {"mode": mode}, deadline_ns=deadline_ns,
                                      observed_until_ns=observed_until_ns)
    return {**base, "result": readback["result"], "app_readback": readback,
            "reason": readback.get("reason"), "no_physical_ble_receipt_claim": True}


def grade_app_mute(before, action, events, after, *, muted, original_model, deadline_ns, observed_until_ns=None):
    """Verify JBV1 APP MUTED's volume-zero route, separately from ESP soft mute."""
    check = "jbv1_mute_on" if muted else "jbv1_mute_off"
    base = {"check": check, "result": "INCOMPLETE", "action": action,
            "scope": "JBV1 APP MUTED current-volume control; ESP soft mute is separate"}
    if type(muted) is not bool or not _bounds(action.get("host_bounds_ns")):
        raise ValueError("app mute needs a boolean target and bounded action")
    if (before.get("fields", {}).get("app_muted") is not (not muted)
            or any(before.get(key) != action.get(key) for key in ("session_id", "boot_id"))):
        return {**base, "reason": "app-mute action has no opposite-state semantic baseline in this session"}
    expected_main = 0 if muted else original_model["mainVolume"]
    expected_mute = original_model["mutedVolume"]
    start = action["host_bounds_ns"][0]
    if _transport_retired(events, start, deadline_ns):
        return {**base, "reason": "detector transport retired during the APP MUTED round trip"}
    writes = [event for event in events if event.get("state") == "detector_command"
              and event.get("commandID") == 0x39 and type(event.get("hostMonotonicNs")) is int
              and start <= event["hostMonotonicNs"] <= deadline_ns]
    if not writes:
        return {**base, "reason": "app-mute action has no actual upstream volume write"}
    write = writes[-1]
    base["upstream_write"] = write
    model = write.get("modelState", {})
    if (write.get("accepted") is not True or model.get("mainVolume") != expected_main
            or model.get("mutedVolume") != expected_mute
            or any(model.get(key) != original_model.get(key) for key in ("savedMainVolume", "savedMutedVolume"))):
        return {**base, "result": "FAIL", "reason": "APP MUTED changed the wrong current or saved detector volume"}
    feedback = [row for row in display_feedback(events, after_ns=write["hostMonotonicNs"], before_ns=deadline_ns)
                if row["main_volume"] == expected_main and row["mute_volume"] == expected_mute]
    if not feedback:
        return {**base, "reason": "APP MUTED lacks independent returned current-volume feedback"}
    base["returned_volume_feedback"] = feedback[0]
    app = grade_state(after, {"app_muted": muted, "main_volume": expected_main, "mute_volume": expected_mute},
                      session_id=before["session_id"], boot_id=before["boot_id"], package=before["package"],
                      start_ns=max(action["host_bounds_ns"][1], feedback[0]["event"]["hostMonotonicNs"]),
                      deadline_ns=deadline_ns, check=check, observed_until_ns=observed_until_ns)
    return {**base, "result": app["result"], "app_readback": app,
            "reason": app.get("reason"), "no_physical_ble_receipt_claim": True}


def grade_detector_volume(events, action, before_model, expected_model, *, deadline_ns):
    """Prove a volume write through the actual upstream command and readback.

    Model state alone cannot pass: a later reqAllVolume command and a complete,
    checksum-valid respAllVolume packet must independently agree. Current and
    saved volume are compared separately so unintended saved-value changes fail.
    """
    check = {"check": "jbv1_setting_readback", "result": "INCOMPLETE", "action": action}
    keys = ("mainVolume", "mutedVolume", "savedMainVolume", "savedMutedVolume")
    if (not _bounds(action.get("host_bounds_ns")) or not set(keys) <= before_model.keys()
            or set(expected_model) != set(keys)
            or any(type(expected_model[key]) is not int or not 0 <= expected_model[key] <= 9 for key in keys)):
        raise ValueError("volume transaction needs complete current/saved baseline and expected values")
    if all(before_model[key] == expected_model[key] for key in keys):
        return {**check, "reason": "volume transaction did not select a changed value"}
    start = action["host_bounds_ns"][0]
    commands = [event for event in events if event.get("state") == "detector_command"
                and type(event.get("hostMonotonicNs")) is int
                and start <= event["hostMonotonicNs"] <= deadline_ns]
    writes = [event for event in commands if event.get("commandID") == 0x39]
    if not writes:
        return {**check, "reason": "no actual volume write reached the upstream detector"}
    write = writes[-1]
    check["upstream_write"] = write
    if (type(write.get("commandSequence")) is not int or write["commandSequence"] <= 0
            or type(write.get("transportGeneration")) is not int or write["transportGeneration"] < 0):
        return {**check, "reason": "volume write lacks its actual upstream command/session identity"}
    if write.get("accepted") is not True:
        return {**check, "result": "FAIL", "reason": "upstream detector rejected the requested volume write"}
    model = write.get("modelState", {})
    if any(not _same(model.get(key), expected_model[key]) for key in keys):
        return {**check, "result": "FAIL", "reason": "upstream volume write changed the wrong current or saved value"}
    reads = [event for event in commands if event.get("commandID") == 0x3C
             and event.get("accepted") is True
             and type(event.get("commandSequence")) is int
             and type(write.get("commandSequence")) is int
             and event["commandSequence"] > write["commandSequence"]
             and event.get("transportGeneration") == write.get("transportGeneration")]
    if not reads:
        return {**check, "reason": "volume write has no subsequent same-session upstream read request"}
    read = reads[-1]
    check["upstream_read_request"] = read
    responses = []
    for event in events:
        now = event.get("hostMonotonicNs")
        if (event.get("state") != "notification_accepted" or event.get("characteristic") != "B2CE"
                or type(now) is not int or not read["hostMonotonicNs"] <= now <= deadline_ns):
            continue
        try:
            raw = bytes.fromhex(event.get("payloadHex", ""))
        except (ValueError, TypeError):
            continue
        if (len(raw) == 11 and raw[:3] == bytes.fromhex("AAD6EA") and raw[3:5] == bytes((0x3D, 5))
                and raw[-1] == 0xAB and raw[-2] == sum(raw[:-2]) % 256):
            responses.append({"event": event, "values": dict(zip(keys, raw[5:9]))})
    if not responses:
        return {**check, "reason": "upstream volume read has no complete checksum-valid response"}
    response = responses[-1]
    check["upstream_read_response"] = response
    if response["values"] != expected_model:
        return {**check, "result": "FAIL", "reason": "independent volume readback differs from the requested values"}
    if any(event.get("transportGeneration") != write.get("transportGeneration") for event in commands
           if event["hostMonotonicNs"] >= write["hostMonotonicNs"]):
        return {**check, "reason": "detector session changed during volume write/readback"}
    return {**check, "result": "PASS", "expected_model": expected_model,
            "timing_scope": "upstream callback and accepted reply timestamps; no physical BLE receipt"}


def accepted_phase(events, phase_index):
    """Find one exact complete accepted table/display bundle for a fixed phase."""
    phase = f"external_{phase_index}"
    requests = [event for event in events if event.get("state") == "stimulus_requested"
                and event.get("expected", {}).get("phase") == phase]
    for request in requests:
        notifications = request.get("notifications", [])
        if not notifications:
            continue
        matched = []
        for notification in notifications:
            accepted = [event for event in events if event.get("state") == "notification_accepted"
                        and event.get("stimulusSequence") == request.get("stimulusSequence")
                        and event.get("emissionOrdinal") == notification.get("ordinal")]
            if len(accepted) != 1:
                break
            event = accepted[0]
            try:
                packet = bytes.fromhex(event.get("payloadHex", ""))
            except (TypeError, ValueError):
                break
            if (len(packet) < 7 or packet[0] != 0xAA or packet[-1] != 0xAB
                    or packet[-2] != sum(packet[:-2]) % 256
                    or event.get("characteristic") != "B2CE"
                    or event.get("payloadHex") != notification.get("bytesHex")
                    or type(event.get("hostMonotonicNs")) is not int
                    or event["hostMonotonicNs"] < request.get("requestedHostMonotonicNs", 0)):
                break
            matched.append(event)
        else:
            if len(matched) == len(notifications):
                alerts = request.get("expected", {}).get("alerts", [])
                active = phase_index in (1, 3, 5)
                band = "ka"
                frequency = 34850 if phase_index == 3 else 34700
                if active and (len(alerts) != 1 or alerts[0].get("band", "").lower() != band
                               or alerts[0].get("frequencyMHz") != frequency
                               or alerts[0].get("direction") != "FRONT"):
                    raise Incomplete("JBV1 phase was filtered or changed before transmission")
                if not active and alerts:
                    raise Incomplete("JBV1 clear phase still contains an authored alert")
                if len(matched) != 2 or [bytes.fromhex(e["payloadHex"])[3] for e in matched] != [0x43, 0x31]:
                    raise Incomplete("JBV1 phase lacks both complete table and detector-display packets")
                table, display = (bytes.fromhex(event["payloadHex"]) for event in matched)
                if (len(table) != 14 or table[:5] != bytes.fromhex("AAD8EA4308")
                        or len(display) != 15 or display[:5] != bytes.fromhex("AAD8EA3109")):
                    raise Incomplete("JBV1 phase packets do not have canonical information framing")
                if active:
                    band_bits = 0x02
                    if (table[5] != 0x11 or int.from_bytes(table[6:8], "big") != frequency
                            or not table[8] or table[9] != 0 or table[10] != 0x20 | band_bits
                            or table[11] != 0x80 or display[5] != 0x06 or display[6] != 0x06):
                        raise Incomplete("accepted JBV1 alert bytes differ from the fixed frequency/direction/count")
                elif table[5:12] != bytes(7) or display[7:10] != bytes(3):
                    raise Incomplete("accepted JBV1 clear did not retire both table and display content")
                return {"phase_index": phase_index, "request": request, "accepted_bundle": matched,
                        "accepted_ns": max(event["hostMonotonicNs"] for event in matched),
                        "expected": ({"band": band, "frequency": f"{frequency/1000:.3f}",
                                      "direction": "FRONT", "counter": "1"} if active else None)}
    return None


def _load(path):
    path = Path(path)
    if path.is_symlink() or not path.is_file() or path.stat().st_size > 32_000_000:
        raise Incomplete("JBV1 evidence is missing, linked or exceeds its read bound")
    value = json.loads(path.read_text())
    if not isinstance(value, dict):
        raise Incomplete("JBV1 evidence must contain an object")
    return value


def _require_pass(result):
    if result.get("result") != "PASS":
        error = BehaviorFailure if result.get("result") == "FAIL" else Incomplete
        raise error(result.get("reason") or result.get("check", "JBV1 observation incomplete"))


def _pump(runner):
    runner.pump()
    if runner.replay:
        problem = runner.replay.health_problem()
        if problem:
            raise Incomplete(problem)


def _wait_app(runner, driver, expected, *, start_ns, label, seconds=45, deadline_ns=None, judge=None):
    from android import AndroidObservationDeadline, AndroidObservationTransient

    def retain(result):
        if not hasattr(driver, "wait_results"):
            driver.wait_results = []
        driver.wait_results.append(result)
        atomic_json(driver.directory/"wait-results.json", {"results": driver.wait_results})
        return result

    deadline = deadline_ns if deadline_ns is not None else time.monotonic_ns() + int(seconds*1e9)
    first = len(driver.observations)
    def evaluate(observed_until_ns=None):
        if judge is not None:
            return {**judge(deadline_ns=deadline, observed_until_ns=observed_until_ns),
                    "observation_deadline_ns": deadline}
        return grade_state(driver.observations[first:], expected,
            session_id=driver.session_id, boot_id=driver.boot_id, package=PACKAGE,
            start_ns=start_ns, deadline_ns=deadline, check=label, observed_until_ns=observed_until_ns)

    result = None
    while time.monotonic_ns() < deadline:
        _pump(runner)
        started = time.monotonic_ns()
        try:
            driver.observe(label, deadline_ns=deadline)
        except AndroidObservationDeadline as exc:
            # A fresh read cannot fit in the remaining budget. Preserve all
            # completed reads and evaluate their actual observation coverage;
            # neither extend the deadline nor pretend its tail was observed.
            diagnostic = {"code": exc.code, "label": label, "retry": False,
                          "host_bounds_ns": [started, time.monotonic_ns()],
                          "observation_retries": deepcopy(list(getattr(exc, "observation_retries", ())))}
            driver.observation_errors.append(diagnostic)
            atomic_json(driver.directory/"observation-errors.json", {"errors": driver.observation_errors})
            break
        except AndroidObservationTransient as exc:
            diagnostic = {"code": exc.code, "label": label,
                          "host_bounds_ns": [started, time.monotonic_ns()]}
            driver.observation_errors.append(diagnostic)
            atomic_json(driver.directory/"observation-errors.json", {"errors": driver.observation_errors})
            _pump(runner)
            continue
        _pump(runner)
        result = evaluate()
        if result["result"] == "PASS" or (judge is not None and result["result"] == "FAIL"):
            return retain(result)
    _pump(runner)
    result = evaluate(observed_until_ns=time.monotonic_ns())
    retain(result)
    if judge is None:
        _require_pass(result)
    return result


def _wait_transaction(runner, driver, action, judge, *, label, seconds=45):
    """Keep reading after optimistic UI until independent causal proof exists.

    One input owns one deadline anchored at input completion. The unchanged
    grader may require a later wholly post-feedback UI capture; INCOMPLETE
    alone permits another read, never another gesture or a fresh deadline.
    """
    if not _bounds(action.get("host_bounds_ns")):
        raise ValueError("transaction observation requires a bounded original action")
    start = action["host_bounds_ns"][1]
    return _wait_app(runner, driver, None, start_ns=start, label=label,
                     deadline_ns=start+int(seconds*1e9), judge=judge)


def _wait_navigation(runner, driver, action, expected, *, label, seconds=45):
    """Observe an asynchronous panel transition after one admitted input."""
    if not _bounds(action.get("host_bounds_ns")):
        raise ValueError("navigation observation requires a bounded original action")
    start = action["host_bounds_ns"][1]
    return _wait_app(runner, driver, expected, start_ns=start, label=label,
                     deadline_ns=start+int(seconds*1e9))


def _wait_phase(runner, phase_index, *, advance=False):
    control = runner.replay.next_change() if advance else None
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        _pump(runner)
        phase = accepted_phase(runner.replay.events, phase_index)
        if phase:
            return {**phase, "control": control}
        time.sleep(.05)
    raise Incomplete("JBV1 phase has no actual accepted complete detector bundle")


def _hold_stage(runner, proof, phase_index, name):
    runner.wait(1.2)
    _pump(runner)
    latest = [event for event in runner.replay.events if event.get("state") == "stimulus_requested"]
    if not latest or latest[-1].get("expected", {}).get("phase") != f"external_{phase_index}":
        raise Incomplete("JBV1 authored phase advanced before its physical observation completed")
    phase = accepted_phase(runner.replay.events, phase_index)
    end = time.monotonic_ns()
    if not phase or end-1_000_000_000 < phase["accepted_ns"]:
        raise Incomplete("JBV1 stable camera control predates its accepted phase")
    stage = {"name": name, "phase_index": phase_index,
             "window_ns": [end-1_000_000_000, end], "accepted_ns": phase["accepted_ns"]}
    proof["stages"].append(stage)
    runner.camera.mark("jbv1_"+name, phase_index=phase_index)
    atomic_json(Path(runner.directory)/"jbv1"/"round-trip.json", proof)


def _journal_app_mute(path, *, intent=None, verified=None, evidence=None):
    value = _load(path)
    if intent is not None:
        value.setdefault("app_mute_intents", []).append(intent)
        value.update(app_mute_restoration="required", stage="app_mute_input_pending")
    if verified is not None:
        value.update(app_mute_restoration="verified" if verified else "unverified",
                     app_mute_restored_evidence=evidence)
    atomic_json(path, value)


def _restore_live_app_mute(runner, driver, recovery_path, original_model):
    """Resolve an owned transient app mute before its upstream fixture stops."""
    saved = _load(recovery_path)
    if not saved.get("app_mute_intents") or saved.get("app_mute_restoration") == "verified":
        return
    observed = driver.observe("cleanup_app_mute")
    if observed["fields"].get("screen") == "v1":
        action = driver.semantic_click("open_volume_for_cleanup", _selector("audioButton", clickable=True))
        observed = _wait_navigation(runner, driver, action, {"screen": "volume"},
                                    label="cleanup_volume_dialog")["witness"]
    if observed["fields"].get("screen") != "volume" or "app_muted" not in observed["fields"]:
        raise Incomplete("owned APP MUTED state is unavailable before emulator shutdown")
    if observed["fields"]["app_muted"]:
        _journal_app_mute(recovery_path, intent=False)
        action = driver.semantic_click("app_mute", _selector("ivSound", clickable=True), value=False)
        before = driver.observations[-1]
        result = _wait_transaction(runner, driver, action,
            lambda **window: grade_app_mute(before, action, runner.replay.events, driver.observations,
                muted=False, original_model=original_model, **window), label="cleanup_app_mute_off")
        _require_pass(result)
        evidence = {"round_trip": result}
    else:
        if (observed["fields"].get("main_volume") != original_model["mainVolume"]
                or observed["fields"].get("mute_volume") != original_model["mutedVolume"]):
            raise Incomplete("unmuted app current volume does not match the original fixture")
        evidence = observed
    _journal_app_mute(recovery_path, verified=True, evidence=evidence)


def run_round_trip(runner):
    """Use the existing admitted DUT/camera/recovery owners for a real app loop.

    Uses distinct Ka alerts and the APP MUTED current-volume route while
    leaving app lockout/location data intact. Every Android mutation is sent
    once, followed only by read attempts.
    """
    from android import AndroidDevice
    from behavior_capture import ReplaySession, jbv1_scenario

    if runner.camera is None or runner.capture_finished or runner.journal is None:
        raise Incomplete("JBV1 round trip requires the existing admitted camera and DUT journal")
    baseline = runner.journal.value["baseline"]
    if (baseline["device"].get("proxy_ble") is not True or baseline["obd"].get("enabled") is not False
            or baseline["slots"].get("enabled") is not False):
        raise Incomplete("first JBV1 slice requires the saved BLE proxy enabled, OBD and AutoPush disabled")
    backend = getattr(runner.args, "android_observation", "uiautomator")
    observer_sha256 = getattr(runner.args, "android_observer_apk_sha256", None)
    device = AndroidDevice.select(runner.args.android_serial, adb=runner.args.adb or "adb",
                                  observation_backend=backend, observer_apk_sha256=observer_sha256)
    info, package = device.info(), device.package_info(PACKAGE)
    if package.version_name != SUPPORTED_VERSION:
        raise Incomplete("JBV1 UI adapter has not been verified for this installed app version")
    _prepare_awake(runner, device, info, backend=backend, observer_sha256=observer_sha256)
    device.launch(PACKAGE)
    initial = device.snapshot()
    if not _disconnected_main(initial):
        raise Incomplete("first JBV1 slice requires the observed original disconnected Main screen")
    directory = Path(runner.directory)/"jbv1"
    directory.mkdir(mode=0o700, exist_ok=False)
    recovery_path = Path(runner.directory)/RECOVERY_FILE
    atomic_json(recovery_path, {"schema": 1, "identity": _identity(runner.expected), "package": PACKAGE,
        "serial": info.serial, "adb": runner.args.adb or "adb", "version_name": package.version_name,
        "observation_backend": backend, "observer_apk_sha256": observer_sha256,
        "version_code": package.version_code, "boot_id": info.boot_id,
        "baseline": {"connected": False, "foreground_activity": initial.foreground_activity},
        "settings_intents": [], "app_mute_baseline": False, "app_mute_intents": [],
        "app_mute_restoration": "not_needed", "restoration": "required", "stage": "backed_up"})
    driver = Jbv1Driver(device, directory/"android", session_id=directory.name+"-"+str(time.monotonic_ns()),
                        package=PACKAGE, read_fields=read_v1_fields)
    driver._record(initial, "original_disconnected_main")
    proof = {"schema": 1, "identity": _identity(runner.expected), "stages": [], "checks": [],
             "collection_completed": False, "app_version": package.version_name,
             "android_release": info.android_release, "android_sdk": info.sdk,
             "scope": "Ka forwarding, APP MUTED volume route, detector mode cycle, clear/fresh alert and app reconnect"}
    runner.plan["jbv1"] = {"proof_file": "jbv1/round-trip.json"}
    atomic_json(Path(runner.directory)/"observations.json", runner.plan)
    atomic_json(directory/"round-trip.json", proof)
    original_model = None
    try:
        runner.browser_open()
        runner.save_display({"bleConnected": 0x07E0, "bleDisconnected": 0xF800,
                             "hideBleIcon": False, "brightness": 200}, "jbv1-topology")
        slots = runner.http.request("/api/autopush/slots")
        slot = slots["activeSlot"]
        if slots["slots"][slot]["alertPersist"] != 0:
            runner.journal.validate_persistence_change(slots, slot)
            runner.journal.persistence_intent(slot, 0)
            runner.http.persistence(slot, slots, 0)
        normal = runner.mode("normal")
        if normal["persist"] != 0 or normal["enabled"] is not False:
            raise Incomplete("JBV1 slice did not enter normal with zero persistence and disabled AutoPush")
        proof["normal_before"] = normal
        runner.replay = ReplaySession(Path(__file__).resolve().parents[2]/"tools/v1replay/.build/v1replay",
                                      directory/"replay", "jbv1", authored=jbv1_scenario())
        runner.replay.start()
        proof["initial_idle"] = runner.replay.release_after_idle(3, pump=runner.pump)
        phase = _wait_phase(runner, 0)
        advertisements = [event for event in runner.replay.events if event.get("state") == "advertising_state"]
        hidden = advertisements[-1] if advertisements else {}
        if not (hidden.get("hiddenAfterSubscribe") is True and hidden.get("hideAfterSubscribeConfigured") is True
                and hidden.get("displaySubscribed") is True and hidden.get("advertising") is False):
            raise Incomplete("upstream emulator advertising was not hidden before Android Connect")
        commands = [event for event in runner.replay.events if event.get("state") == "detector_command"]
        if not commands:
            raise Incomplete("no admitted DUT upstream command/session identity")
        proof.update(upstream_generation=commands[-1]["transportGeneration"], hidden_upstream=hidden)
        _hold_stage(runner, proof, 0, "before_phone")
        action = driver.semantic_click("connect", _selector("btConnect", text="Connect", clickable=True))
        connected = _wait_navigation(runner, driver, action, {"connected": True, "has_alert": False},
                                     label="jbv1_connection", seconds=60)
        proof["checks"].append({**connected, "check": "jbv1_connection", "hidden_upstream": hidden})
        _hold_stage(runner, proof, 0, "connected_idle")

        phase = _wait_phase(runner, 1, advance=True)
        alert = _wait_app(runner, driver, {"connected": True, "has_alert": True, "band": "ka",
            "frequency": "34.700", "counter": "1"}, start_ns=phase["accepted_ns"], label="ka_live")
        _hold_stage(runner, proof, 1, "ka_live")

        # Exercise the mode cycle alongside the held Ka alert. Bind each
        # fresh gesture to its visible live counter, then read the separate
        # mode field and independent returned detector bits.
        before = driver.observations[-1]
        original_mode = before["fields"]["mode"]
        cycle = {"L": "A", "A": "l", "l": "L"}
        if original_mode not in cycle:
            raise Incomplete("JBV1 mode cycle baseline is not one of the observed US modes")
        target = cycle[original_mode]
        action = driver.semantic_long_click("mode", _selector("tvStatus", text="1", clickable=True), value=target)
        before = driver.observations[-1]
        result = _wait_transaction(runner, driver, action,
            lambda **window: grade_detector_mode(before, action, runner.replay.events, driver.observations,
                mode=target, **window), label="mode_changed")
        proof["checks"].append(result)
        _require_pass(result)
        proof["mode_restoration"] = []
        while target != original_mode:
            target = cycle[target]
            action = driver.semantic_long_click("mode_restore", _selector("tvStatus", text="1", clickable=True), value=target)
            before_restore = driver.observations[-1]
            restored_mode = _wait_transaction(runner, driver, action,
                lambda **window: grade_detector_mode(before_restore, action, runner.replay.events, driver.observations,
                    mode=target, **window), label="mode_restored")
            proof["mode_restoration"].append({"action": action, "round_trip": restored_mode})
            _require_pass(restored_mode)

        action = driver.semantic_click("open_volume", _selector("audioButton", clickable=True))
        volume = _wait_navigation(runner, driver, action, {"screen": "volume", "app_muted": False},
                                  label="original_volume_dialog")["witness"]
        _pump(runner)
        original_model = [event["modelState"] for event in runner.replay.events
                          if event.get("state") == "detector_command"][-1]
        if (volume["fields"].get("main_volume") != original_model["mainVolume"]
                or volume["fields"].get("mute_volume") != original_model["mutedVolume"]
                or original_model["mainVolume"] == 0):
            raise Incomplete("app and independent detector current volumes disagree before mute")
        for muted, stage in ((True, "ka_muted"), (False, "ka_unmuted")):
            _journal_app_mute(recovery_path, intent=muted)
            action = driver.semantic_click("app_mute", _selector("ivSound", clickable=True), value=muted)
            before = driver.observations[-1]
            result = _wait_transaction(runner, driver, action,
                lambda **window: grade_app_mute(before, action, runner.replay.events, driver.observations,
                    muted=muted, original_model=original_model, **window), label=stage)
            proof["checks"].append(result)
            _require_pass(result)
            if not muted:
                _journal_app_mute(recovery_path, verified=True, evidence=result)
            _hold_stage(runner, proof, 1, stage)
        action = driver.semantic_click("close_volume", _selector("ivClose", clickable=True))
        _wait_navigation(runner, driver, action, {"screen": "v1"}, label="volume_closed")

        clears = []
        for index, name in ((2, "first_clear"), (3, "fresh_alert"), (4, "second_clear")):
            phase = _wait_phase(runner, index, advance=True)
            expected = ({"connected": True, "has_alert": True, "band": "ka", "frequency": "34.850", "counter": "1"}
                        if index == 3 else {"connected": True, "has_alert": False})
            observed = _wait_app(runner, driver, expected, start_ns=phase["accepted_ns"], label=name)
            _hold_stage(runner, proof, index, name)
            if index == 3:
                proof["checks"].append({"check": "jbv1_alert", "result": "PASS", "first": alert, "fresh": observed})
            else:
                clears.append(observed)

        # Disconnect the real app only; the DUT upstream session stays intact.
        device.force_stop(PACKAGE)
        device.launch(PACKAGE)
        off = driver.observe("disconnected_main")
        if off["fields"].get("connected") is not False:
            raise Incomplete("app disconnect did not recover the explicit disconnected Main control")
        _hold_stage(runner, proof, 4, "disconnected_idle")
        action = driver.semantic_click("reconnect", _selector("btConnect", text="Connect", clickable=True))
        recovered = _wait_navigation(runner, driver, action, {"connected": True, "has_alert": False},
                                     label="reconnected_idle", seconds=60)
        _hold_stage(runner, proof, 4, "reconnected_idle")
        phase = _wait_phase(runner, 5, advance=True)
        recovered_alert = _wait_app(runner, driver, {"connected": True, "has_alert": True,
            "band": "ka", "frequency": "34.700", "counter": "1"},
            start_ns=phase["accepted_ns"], label="reconnected_ka")
        _hold_stage(runner, proof, 5, "reconnected_ka")
        proof["checks"].append({"check": "jbv1_reconnect", "result": "PASS", "disconnected": off,
                                "reconnected": recovered, "fresh_alert": recovered_alert})
        phase = _wait_phase(runner, 6, advance=True)
        clears.append(_wait_app(runner, driver, {"connected": True, "has_alert": False},
            start_ns=phase["accepted_ns"], label="final_clear"))
        _hold_stage(runner, proof, 6, "final_clear")
        proof["checks"].append({"check": "jbv1_clear", "result": "PASS", "clear_observations": clears})
        _pump(runner)
        if any(event.get("transportGeneration") != proof["upstream_generation"] for event in runner.replay.events
               if event.get("state") == "detector_command"):
            raise Incomplete("upstream emulator changed session while the actual app was connected")
        after = runner.status()
        if any(after[key] != normal[key] for key in ("git", "image", "boot", "mode", "slot", "persist", "enabled")):
            raise Incomplete("DUT identity or admitted configuration changed during the app round trip")
        proof["normal_after"] = after
        proof["collection_completed"] = True
    finally:
        if original_model is not None and runner.replay is not None:
            try:
                _restore_live_app_mute(runner, driver, recovery_path, original_model)
            except BaseException as exc:
                proof["app_mute_cleanup_error"] = f"{type(exc).__name__}: {exc}"
                proof["checks"].append({"check": "jbv1_app_mute_cleanup",
                    "result": "FAIL" if isinstance(exc, BehaviorFailure) else "INCOMPLETE",
                    "reason": proof["app_mute_cleanup_error"]})
                _journal_app_mute(recovery_path, verified=False, evidence=proof["app_mute_cleanup_error"])
                proof["collection_completed"] = False
        proof["android_observations"] = driver.observations
        proof["android_actions"] = driver.actions
        proof["android_observation_errors"] = driver.observation_errors
        proof["android_wait_results"] = getattr(driver, "wait_results", [])
        if runner.replay:
            replay_result = runner.replay.finish(proof["collection_completed"])
            runner.replay = None
            proof["replay_sha256"] = hashlib.sha256((directory/"replay"/"behavior_replay_result.json").read_bytes()).hexdigest()
            proof["collection_completed"] = proof["collection_completed"] and replay_result["lifecycle_completed"]
        atomic_json(directory/"round-trip.json", proof)
        runner.checks.extend(proof["checks"])
    if not proof["collection_completed"]:
        raise Incomplete("JBV1 collection, source lifecycle or owned APP MUTED restoration is incomplete")
    runner.observe_replay_target()
    return []


@lru_cache(maxsize=32)
def _ble_rune(width, height):
    """Rasterize the shipping Bluetooth rune, independent of its observed hue."""
    import numpy as np
    from PIL import Image, ImageDraw

    image = Image.new("L", (20, 20))
    draw = ImageDraw.Draw(image)
    draw.rectangle((9, 1, 10, 18), fill=255)
    for offset in (-1, 0, 1):
        for start, end in (((10+offset, 1), (15+offset, 6)), ((15+offset, 6), (10+offset, 10)),
                           ((10+offset, 10), (15+offset, 14)), ((15+offset, 14), (10+offset, 19)),
                           ((5+offset, 6), (10+offset, 10)), ((5+offset, 14), (10+offset, 10))):
            draw.line((start, end), fill=255, width=1)
    ys, xs = np.where(np.asarray(image) > 0)
    image = image.crop((int(xs.min()), int(ys.min()), int(xs.max()+1), int(ys.max()+1)))
    return np.asarray(image.resize((width, height), Image.Resampling.BILINEAR)) >= 80


def observe_ble_badge(rgb, registration):
    """Read the whole registered physical glyph and its sentinel hue.

    The bounded region follows the existing camera reader's calibrated pose.
    Matching the shipping bind-rune geometry rejects an arbitrary colored patch;
    no expected connected/disconnected state enters the reader.
    """
    import numpy as np
    from behavior_visual import _color
    from read_replay_fields import registered_pixels

    pixels = registered_pixels(rgb, registration)
    left, top = 260, 407
    region = pixels[top:460, left:315]
    hue = _color(region, minimum_pixels=50)
    value = region.max(axis=2)
    spread = region.max(axis=2).astype(float)-region.min(axis=2)
    mask = (value >= max(25., float(np.percentile(value, 99))*.4)) & (spread >= value*.5)
    ys, xs = np.where(mask)
    result = {"state": "unreadable", "color": hue.get("color"), "hue": hue,
              "region": [left, top, 55, 53], "glyph_score": None}
    if not len(xs):
        return {**result, "reason": "no visible complete Bluetooth glyph"}
    glyph = mask[ys.min():ys.max()+1, xs.min():xs.max()+1]
    height, width = glyph.shape
    if not (14 <= width <= 30 and 24 <= height <= 42):
        return {**result, "reason": "Bluetooth glyph extent is incomplete or outside its calibrated size"}
    template = _ble_rune(width, height)
    score = float(2*(template & glyph).sum()/max(1, template.sum()+glyph.sum()))
    result.update(glyph_score=score, bounds=[left+int(xs.min()), top+int(ys.min()), width, height])
    if score < .78 or hue.get("color") is None:
        return {**result, "reason": "visible content does not identify the complete Bluetooth rune and hue"}
    return {**result, "state": "readable"}


def observe_jbv1_primary(rgb, registration):
    from behavior_encounter import observe_primary
    from read_replay_fields import registered_pixels

    observed = observe_primary(rgb, registration)
    muted = observe_muted_primary(registered_pixels(rgb, registration))
    physical_muted = None
    if muted["state"] == "readable":
        observed.update(band=muted["band"], direction=muted["direction"])
        physical_muted = True
    elif (muted["badge"]["state"] == "absent" and observed["band"] is not None
          and observed["direction"] is not None):
        physical_muted = False
    return {**observed, "physical_muted": physical_muted, "muted_primary": muted,
            "ble_badge": observe_ble_badge(rgb, registration)}


@lru_cache(maxsize=128)
def _muted_source_mask(kind):
    """Rasterize shipping font and arrow geometry, never captured pixels."""
    import numpy as np
    from PIL import Image, ImageDraw
    from read_replay_fields import CARD_GLYPHS

    if kind == "MUTED" or kind.startswith("badge:"):
        glyphs = {**CARD_GLYPHS, "U": (0x3F, 0x40, 0x40, 0x40, 0x3F)}
        ink = np.zeros((16, 61), dtype=np.uint8)
        text = "MUTED" if kind == "MUTED" else kind[6:]
        # The second opaque classic-font pass replaces both on and off cells.
        for shift in (0, 1):
            for index, character in enumerate(text):
                for column in range(6):
                    for row in range(8):
                        on = column < 5 and bool(glyphs[character][column] & (1 << row))
                        ink[row*2:(row+1)*2, shift+index*12+column*2:shift+index*12+(column+1)*2] = on
        return ink[:14, :59].astype(bool)
    elif kind in {"Ka", "K", "X", "L"}:
        font = (Path(__file__).resolve().parents[2]/"include/FreeSansBold24pt7b.h").read_text()
        bitmap = font.split("FreeSansBold24pt7bBitmaps[] PROGMEM = {", 1)[1].split("};", 1)[0]
        bits = np.unpackbits(np.array([int(value, 16) for value in re.findall(r"0x([0-9A-Fa-f]{2})", bitmap)],
                                      dtype=np.uint8))
        metrics = [tuple(map(int, values)) for values in re.findall(
            r"\{\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+),\s*(-?\d+),\s*(-?\d+)\s*\}", font)]
        if len(metrics) != 95:
            raise Incomplete("shipping band font metrics are unavailable")
        ink, cursor = np.zeros((70, 150), dtype=np.uint8), 0
        for character in kind:
            offset, width, height, advance, xoff, yoff = metrics[ord(character)-32]
            ink[40+yoff:40+yoff+height, cursor+xoff:cursor+xoff+width] = (
                bits[offset*8:offset*8+width*height].reshape(height, width))
            cursor += advance
    else:
        image = Image.new("L", (125, 80))
        draw = ImageDraw.Draw(image)
        # display_arrow.cpp: scale .98, widths122, front height68, rear29,
        # notch61x7; the side arrow has a64x21 bar and27x42 heads.
        if kind == "FRONT":
            draw.polygon(((61, 0), (0, 68), (122, 68)), fill=1)
            draw.rectangle((31, 68, 91, 74), fill=1)
        elif kind == "REAR":
            draw.polygon(((0, 7), (122, 7), (61, 35)), fill=1)
            draw.rectangle((31, 0, 91, 7), fill=1)
        elif kind == "SIDE":
            draw.rectangle((29, 11, 92, 31), fill=1)
            draw.polygon(((2, 21), (29, 0), (29, 42)), fill=1)
            draw.polygon(((119, 21), (92, 0), (92, 42)), fill=1)
        else:
            raise ValueError("unsupported muted source geometry")
        ink = np.asarray(image)
    ys, xs = np.where(ink)
    return ink[ys.min():ys.max()+1, xs.min():xs.max()+1].astype(bool)


def _shape_score(observed, template):
    import numpy as np
    from PIL import Image

    fitted = np.asarray(Image.fromarray(template.astype(np.uint8)*255).resize(
        (observed.shape[1], observed.shape[0]), Image.Resampling.BILINEAR)) >= 100
    return float(2*(observed & fitted).sum()/max(1, observed.sum()+fitted.sum()))


def _neutral_region(pixels, rectangle):
    import numpy as np

    x0, y0, x1, y1 = rectangle
    region = pixels[y0:y1, x0:x1]
    high, low = region.max(axis=2), region.min(axis=2)
    floor = max(40., float(np.percentile(high, 98))*.52)
    return region, (high >= floor) & (high.astype(float)-low < np.maximum(25., high*.30))


def _read_neutral_shape(pixels, rectangle, kind, extent, threshold=.87):
    import numpy as np

    _, mask = _neutral_region(pixels, rectangle)
    ys, xs = np.where(mask)
    result = {"state": "unreadable", "kind": kind, "score": None}
    if not len(xs):
        return result
    glyph = mask[ys.min():ys.max()+1, xs.min():xs.max()+1]
    height, width = glyph.shape
    result["bounds"] = [rectangle[0]+int(xs.min()), rectangle[1]+int(ys.min()), width, height]
    if not (extent[0] <= width <= extent[1] and extent[2] <= height <= extent[3]):
        return result
    template = _muted_source_mask(kind)
    score = _shape_score(glyph, template)
    # Ka has two independent glyphs. Neither may disappear into an aggregate
    # score dominated by the other letter.
    parts = ((0, 30), (32, 56)) if kind == "Ka" else ((0, template.shape[1]),)
    part_scores = [_shape_score(glyph[:, round(left*width/template.shape[1]):round(right*width/template.shape[1])],
                                template[:, left:right]) for left, right in parts]
    result.update(score=score, component_scores=part_scores)
    if score >= threshold and min(part_scores) >= threshold:
        result["state"] = "readable"
    return result


@lru_cache(maxsize=32)
def _badge_character_bank(width, height):
    import numpy as np
    from PIL import Image
    from read_replay_fields import CARD_GLYPHS

    names = tuple(sorted(character for character in set(CARD_GLYPHS) | {"U"} if character.isalpha()))
    result = []
    for index, left in enumerate(range(0, 59, 12)):
        right = min(left+11, 59)
        x0, x1 = round(left*width/59), round(right*width/59)
        masks = []
        for character in names:
            text = "MUTED"[:index]+character+"MUTED"[index+1:]
            source = _muted_source_mask("badge:"+text)[:, left:right]
            masks.append(np.asarray(Image.fromarray(source.astype(np.uint8)*255).resize(
                (x1-x0, height), Image.Resampling.BILINEAR)) >= 100)
        bank = np.array(masks)
        result.append((x0, x1, names, bank, bank.sum(axis=(1,2))))
    return result


def _decode_badge_word(word):
    import numpy as np

    letters, margins, parts, best_scores = [], [], [], []
    for index, (left, right, names, bank, totals) in enumerate(_badge_character_bank(word.shape[1], word.shape[0])):
        cell = word[:, left:right]
        scores = 2*(bank & cell).sum(axis=(1,2))/np.maximum(1, totals+cell.sum())
        order = np.argsort(scores)
        letters.append(names[order[-1]])
        margins.append(float(scores[order[-1]]-scores[order[-2]]))
        best_scores.append(float(scores[order[-1]]))
        parts.append(float(scores[names.index("MUTED"[index])]))
    return {"decoded_text": "".join(letters), "character_margins": margins,
            "component_scores": parts, "decoded_component_scores": best_scores,
            "fit_score": sum(best_scores)/len(best_scores)}


def _read_muted_badge(pixels):
    import numpy as np

    rectangle = (545, 180, 745, 240)
    region, mask = _neutral_region(pixels, rectangle)
    result = {"state": "unreadable", "text": None, "score": None}
    ys, xs = np.where(mask)
    if int(mask.sum()) < 50:
        return {**result, "state": "absent"}
    badge = region[ys.min():ys.max()+1, xs.min():xs.max()+1]
    height, width = badge.shape[:2]
    if not (155 <= width <= 190 and 35 <= height <= 49):
        return result
    value = badge.max(axis=2)
    inner = np.zeros(value.shape, dtype=bool)
    inner[round(height*.16):round(height*.84), round(width*.16):round(width*.84)] = True
    dark = (value < float(np.percentile(value, 75))*.50) & inner
    # Anchor the font to the whole badge, not the thresholded text's tight
    # bounding box. One optical edge pixel must not change all five character
    # pitches. The shipping badge is110x26; its first text cursor is (25,5) and
    # the two opaque size2 passes occupy a59x14 ink field at fixed12px pitch.
    word_x, word_y = round(25*width/110), round(5*height/26)
    word_w, word_h = round(59*width/110), round(14*height/26)
    template = _muted_source_mask("MUTED")
    # A thresholded outer edge can move by a pixel. Fit one shared font lattice
    # inside that uncertainty using the best independently decoded letter at
    # every position, without supplying the desired word to the fitting score.
    fits = []
    for dx in (-1, 0, 1):
        for dy in (-1, 0, 1):
            for dh in (-1, 0, 1):
                for dw in (-1, 0, 1):
                    candidate = dark[word_y+dy:word_y+dy+word_h+dh,
                                     word_x+dx:word_x+dx+word_w+dw]
                    decoded = _decode_badge_word(candidate)
                    # Admit a font lattice only when every independently
                    # decoded character is complete and uniquely identified.
                    # This preference does not inspect the decoded word.
                    admitted = min(decoded["decoded_component_scores"]) >= .75 and min(decoded["character_margins"]) >= .01
                    fits.append((admitted, decoded["fit_score"], -(abs(dx)+abs(dy)+abs(dh)+abs(dw)), dx, dy, dh, dw))
    _, _, _, dx, dy, dh, dw = max(fits)
    word_x, word_y, word_h, word_w = word_x+dx, word_y+dy, word_h+dh, word_w+dw
    word = dark[word_y:word_y+word_h, word_x:word_x+word_w]
    allowed = np.zeros(dark.shape, dtype=bool)
    allowed[max(0,word_y-2):word_y+word_h+2, max(0,word_x-2):word_x+word_w+2] = True
    extra_dark = int((dark & ~allowed).sum())
    score = _shape_score(word, template)
    decoded = _decode_badge_word(word)
    result.update(score=score, **decoded,
                  text_bounds=[word_x, word_y, word_w, word_h],
                  text_geometry="shipping badge envelope and bounded shared font lattice",
                  extra_dark_pixels=extra_dark,
                  bounds=[rectangle[0]+int(xs.min()), rectangle[1]+int(ys.min()), width, height])
    if (score >= .84 and min(decoded["component_scores"]) >= .75 and decoded["decoded_text"] == "MUTED"
            and min(decoded["character_margins"]) >= .01
            and extra_dark <= max(4, round(word.size*.01))):
        result.update(state="readable", text="MUTED")
    return result


def observe_muted_primary(pixels):
    """Read full neutral glyphs only beside the complete shipping MUTED badge.

    This narrow extension leaves the ordinary unmuted replay reader unchanged.
    Every candidate is decoded before any expected band or direction is known.
    """
    badge = _read_muted_badge(pixels)
    bands = [_read_neutral_shape(pixels, rectangle, kind, extent) for kind, rectangle, extent in (
        ("L", (315, 175, 400, 250), (25, 65, 45, 65)),
        ("Ka", (315, 247, 430, 323), (75, 100, 45, 65)),
        ("K", (315, 320, 400, 390), (35, 65, 45, 65)),
        ("X", (315, 389, 400, 460), (35, 65, 45, 65)))]
    arrows = [_read_neutral_shape(pixels, rectangle, kind, extent, threshold=.90)
              for kind, rectangle, extent in (
        ("FRONT", (990, 178, 1195, 309), (155, 195, 95, 125)),
        ("SIDE", (990, 301, 1195, 369), (155, 195, 48, 68)),
        ("REAR", (990, 364, 1195, 421), (155, 195, 40, 57)))]
    selected_bands = [item for item in bands if item["state"] == "readable"]
    selected_arrows = [item for item in arrows if item["state"] == "readable"]
    readable = badge["state"] == "readable" and len(selected_bands) == len(selected_arrows) == 1
    return {"state": "readable" if readable else "unreadable", "badge": badge,
            "band": {"L": "laser", "Ka": "ka", "K": "k", "X": "x"}[selected_bands[0]["kind"]] if readable else None,
            "direction": selected_arrows[0]["kind"] if readable else None,
            "band_candidates": bands, "direction_candidates": arrows}


STAGE_PHASES = (("before_phone", 0), ("connected_idle", 0), ("ka_live", 1), ("ka_muted", 1),
                ("ka_unmuted", 1), ("first_clear", 2), ("fresh_alert", 3), ("second_clear", 4),
                ("disconnected_idle", 4), ("reconnected_idle", 4), ("reconnected_ka", 5), ("final_clear", 6))


def _validate_stage_contract(proof, events):
    """Bind physical windows to their prescribed input and causal app result."""
    stages = proof.get("stages", [])
    if tuple(stage.get("name") for stage in stages) != tuple(name for name, _ in STAGE_PHASES):
        raise Incomplete("JBV1 camera evidence lacks the complete ordered round-trip states")
    phases = {index: accepted_phase(events, index) for index in range(7)}
    if any(phase is None for phase in phases.values()):
        raise Incomplete("JBV1 camera contract lacks a complete accepted input phase")
    for index in range(6):
        next_request = phases[index+1]["request"].get("requestedHostMonotonicNs")
        if type(next_request) is not int or phases[index]["accepted_ns"] >= next_request:
            raise Incomplete("JBV1 accepted phase order is inconsistent")
    previous_end = 0
    for stage, (_, phase_index) in zip(stages, STAGE_PHASES):
        bounds = stage.get("window_ns")
        if (type(stage.get("phase_index")) is not int or stage["phase_index"] != phase_index
                or not _bounds(bounds) or bounds[0] < phases[phase_index]["accepted_ns"]
                or not 500_000_000 <= bounds[1]-bounds[0] <= 2_000_000_000 or bounds[0] < previous_end
                or (phase_index < 6 and bounds[1] > phases[phase_index+1]["request"]["requestedHostMonotonicNs"])):
            raise Incomplete("JBV1 camera window is outside its prescribed accepted phase")
        previous_end = bounds[1]
    receipts = {}
    for name, muted in (("jbv1_mute_on", True), ("jbv1_mute_off", False)):
        checks = [check for check in proof.get("checks", []) if check.get("check") == name]
        if len(checks) != 1 or checks[0].get("result") != "PASS":
            raise Incomplete("JBV1 camera contract lacks a unique successful app-mute transaction")
        check = checks[0]
        action = check.get("action", {})
        event = check.get("returned_volume_feedback", {}).get("event", {})
        witness = check.get("app_readback", {}).get("witness", {})
        bounds = witness.get("host_bounds_ns")
        if (not _bounds(action.get("host_bounds_ns")) or action.get("value") is not muted
                or event not in events or type(event.get("hostMonotonicNs")) is not int
                or witness not in proof.get("android_observations", []) or not _bounds(bounds)
                or witness.get("fields", {}).get("app_muted") is not muted
                or bounds[0] < max(action["host_bounds_ns"][1], event["hostMonotonicNs"])):
            raise Incomplete("JBV1 physical app-mute window lacks its retained causal UI/feedback receipt")
        receipts[name] = {"action_ns": action["host_bounds_ns"][0], "verified_ns": bounds[1]}
    by_name = {stage["name"]: stage for stage in stages}
    if (by_name["ka_live"]["window_ns"][1] > receipts["jbv1_mute_on"]["action_ns"]
            or by_name["ka_muted"]["window_ns"][0] < receipts["jbv1_mute_on"]["verified_ns"]
            or by_name["ka_muted"]["window_ns"][1] > receipts["jbv1_mute_off"]["action_ns"]
            or by_name["ka_unmuted"]["window_ns"][0] < receipts["jbv1_mute_off"]["verified_ns"]):
        raise Incomplete("JBV1 physical app-mute windows do not follow their verified control states")
    return phases


def analyze_round_trip(directory, *, frames_factory=None):
    """Read stable physical screen states from the existing admitted capture.

    Each observation window belongs to an actual accepted phase and is retained
    before phase advance. This first slice proves content while the real app is
    connected; it makes no short-alert, Android-render or precise latency claim.
    """
    from behavior_capture import RecordedFrames
    from behavior_visual import _absent, _reference, _visible

    directory = Path(directory)
    proof_path = directory / "jbv1" / "round-trip.json"
    proof = _load(proof_path)
    plan = _load(directory / "observations.json")
    if (plan.get("capture_completed") is not True or proof.get("identity") != plan.get("identity")
            or proof.get("collection_completed") is not True):
        raise Incomplete("JBV1 camera analysis needs the completed identity-bound collection")
    replay_path = directory / "jbv1" / "replay" / "behavior_replay_result.json"
    if hashlib.sha256(replay_path.read_bytes()).hexdigest() != proof.get("replay_sha256"):
        raise Incomplete("JBV1 replay evidence changed after collection")
    replay = _load(replay_path)
    if replay.get("lifecycle_completed") is not True:
        raise Incomplete("JBV1 replay lifecycle did not complete")
    events = replay.get("events", [])
    if any(event.get("state") in ("notification_dropped", "notification_skipped") for event in events):
        raise Incomplete("JBV1 replay dropped or skipped a required notification")
    stages = proof.get("stages", [])
    phases = _validate_stage_contract(proof, events)
    frames = (frames_factory or RecordedFrames)(directory / "camera")
    results, topology, reference = [], [], None
    for stage in stages:
        bounds = stage.get("window_ns")
        phase = phases[stage["phase_index"]]
        # A complete source-frame stream is required even though this slice
        # deliberately grades settled content rather than response latency.
        rows = frames.native_observations(*bounds, observe_jbv1_primary)
        row_path = directory / "jbv1" / (stage["name"] + "-pixels.json")
        atomic_json(row_path, {"stage": stage, "observations": rows})
        status, reason = "PASS", None
        if phase["expected"] is None:
            timed = [{**row, "time_s": row["host_monotonic_ns"]/1e9} for row in rows]
            if reference is None:
                reference, reason = _reference(timed)
                if reason:
                    status = "INCOMPLETE"
            else:
                classified = [_absent(row, reference) for row in rows]
                if any(item[0] == "present" for item in classified):
                    status, reason = "FAIL", "alert content remained in a required clear state"
                elif any(item[0] != "absent" for item in classified):
                    status, reason = "INCOMPLETE", "clear state lacks visible controls or the original idle placeholder"
        else:
            expected = {**phase["expected"], "physical_muted": stage["name"] == "ka_muted"}
            wrong = [row for row in rows if _visible(row) and all(row.get(key) is not None for key in expected)
                     and any(row[key] != value for key, value in expected.items())]
            unreadable = [row for row in rows if not _visible(row) or any(row.get(key) is None for key in expected)]
            if wrong:
                status, reason = "FAIL", "readable physical primary content differs from the accepted phase"
            elif unreadable:
                status, reason = "INCOMPLETE", "required physical primary content is unreadable"
        results.append({"name": stage["name"], "result": status, "reason": reason,
                        "window_ns": bounds, "expected": phase["expected"], "native_frames": len(rows),
                        "source_first": rows[0] if rows else None, "source_last": rows[-1] if rows else None,
                        "pixels_path": row_path.name})
        expected_color = "red" if stage["name"] in ("before_phone", "disconnected_idle") else "green"
        badges = [row.get("ble_badge", {}) for row in rows]
        wrong_badges = [badge for badge in badges if badge.get("state") == "readable" and badge.get("color") != expected_color]
        missing_badges = [badge for badge in badges if badge.get("state") != "readable"]
        topology.append({"name": stage["name"], "expected_color": expected_color,
            "result": "FAIL" if wrong_badges else "INCOMPLETE" if missing_badges or not badges else "PASS",
            "wrong_badges": wrong_badges[:3], "unreadable_badges": missing_badges[:3],
            "native_frames": len(badges), "pixels_path": row_path.name})
    statuses = [result["result"] for result in results]
    result = {"check": "jbv1_visual", "result": "FAIL" if "FAIL" in statuses else
              "PASS" if statuses and all(status == "PASS" for status in statuses) else "INCOMPLETE",
              "states": results, "scope": "stable physical primary content and clear while actual JBV1 is connected",
              "short_alert_and_latency_qualified": False}
    atomic_json(directory / "jbv1" / "visual-result.json", result)
    hidden = proof.get("hidden_upstream", {})
    isolated = (hidden.get("hiddenAfterSubscribe") is True and hidden.get("displaySubscribed") is True
                and hidden.get("hideAfterSubscribeConfigured") is True and hidden.get("advertising") is False)
    generations = {event.get("transportGeneration") for event in events if event.get("state") == "detector_command"}
    isolated = isolated and generations == {proof.get("upstream_generation")}
    topo_statuses = [state["result"] for state in topology]
    topology_result = {"check": "jbv1_topology", "result": "FAIL" if "FAIL" in topo_statuses else
        "PASS" if isolated and topo_statuses and all(status == "PASS" for status in topo_statuses) else "INCOMPLETE",
        "states": topology, "upstream_isolation_verified": isolated,
        "scope": "physical DUT proxy glyph red/green/red/green plus hidden upstream and unchanged upstream session"}
    atomic_json(directory/"jbv1"/"topology-result.json", topology_result)
    return [result, topology_result]
