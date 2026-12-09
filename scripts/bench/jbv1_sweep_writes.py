"""Six-slot sweep runtime components for the existing behavior Runner.

The rig owner supplies the same live replay/Driver and owns final Android/DUT
restoration. No public adapter or historical two-slot capture grader is changed.
"""

from copy import deepcopy
import base64
import binascii
import hashlib
import json
import math
import os
from pathlib import Path
import re
import time
from types import SimpleNamespace

from android import AndroidControlError, OBSERVER_VERSION, Selector, parse_ui
from behavior_capture import ReplaySession, CaptureError, is_idle_notification
from behavior_state import Incomplete, atomic_json
from jbv1 import (
    PACKAGE,
    _admit,
    _bounds,
    _pump,
    _require_pass,
    _wait_app,
    grade_state,
    _selector,
)
from jbv1_controls import _command_valid, _packet
from jbv1_programming_contract import (
    MUTATIONS,
    _exact,
    _native_input,
    _returned,
    find_user_bytes_baseline,
)
from jbv1_sweep_write_contract import (
    _Mismatch as SweepMismatch,
    _commands,
    _definitions,
    _queue_order,
    _replies,
    _table,
    find_sweep_baseline,
    grade_sweep_write,
    sweep_write_target,
)
from jbv1_sweeps import (
    _Navigation as SharedNavigation,
    _Owner as CacheOwner,
    _catalog_baseline,
    _catalog_rows,
    _cf_selector,
    _owned_cache,
)
from jbv1_sweep_editor import (
    EditorNavigation,
    EDITOR_ACTIVITY,
    OWNED_NAME,
    OWNED_EDITOR_NAME,
    SAVE_TARGET,
    admit_editor,
    admit_inventory,
    verify_inventory,
    read_fields,
)

RECOVERY_FILE = "jbv1-sweep-write-recovery.json"
SCOPE = "fixed six-slot sweep Save/commit/readback, separate CF setup, original full model and owned generated-row cleanup"
RELEVANT = {
    "detector_command",
    "notification_requested",
    "notification_accepted",
    "notification_delayed",
    "notification_dropped",
    "notification_skipped",
    "session_transport",
}


def _zero_input_set_text_refusal(error, action, driver, body, target):
    """Authenticate this selected controller's completed, zero-input refusal."""
    if not isinstance(error, AndroidControlError) or error.code != "controller_rejected_or_uncertain":
        return False
    receipt = dict(error.control_receipt)
    requested = f"{_table(target)[1]['upperMHz'] / 1000:.3f}"
    expected = {
        "response_admitted": True, "control_error": "target_not_unique",
        "action_attempted": "false", "accepted": "unknown", "control_action": "set_text",
        "input_method": "semantic_set_text", "control_protocol": "4", "control_version": OBSERVER_VERSION,
        "action_id": "2097152", "target_role": "anchor", "target_steps": 0,
        "context_validated": "false", "context_count": "3", "context_mode": "positive_context",
        "before_ns": "0", "action_start_ns": "0", "action_end_ns": "0",
        "set_text_cache_clear_count": "1", "target_base64": "", "requested_text": requested,
        "requested_text_base64": base64.b64encode(requested.encode("ascii")).decode(),
    }
    if any(not _exact(receipt.get(key), value) for key, value in expected.items()):
        return False
    snapshot = error.snapshot
    sources = [r for r in driver.observations if r.get("source_id") == action.get("source_id")]
    if snapshot is None or len(sources) != 1 or not isinstance(error.raw_control_response, str):
        return False
    source, raw = sources[0], action.get("raw_source") or {}
    xml = snapshot.raw_xml.encode() if isinstance(snapshot.raw_xml, str) else snapshot.raw_xml
    digest = hashlib.sha256(xml).hexdigest()
    if (action.get("outcome") != "error" or action.get("error_code") != error.code
            or action.get("kind") != "set_owned_ka_upper" or action.get("value") != requested
            or action.get("input_method") != "semantic_set_text"
            or not _exact(action.get("control_receipt"), receipt)
            or not _exact(action.get("host_bounds_ns"), [error.host_start_ns, error.host_end_ns])
            or not _bounds(action.get("host_bounds_ns"))
            or action.get("session_id") != driver.session_id or source.get("session_id") != driver.session_id
            or action.get("boot_id") != driver.boot_id or source.get("boot_id") != driver.boot_id
            or snapshot.boot_id != driver.boot_id or snapshot.foreground_activity != EDITOR_ACTIVITY
            or source.get("foreground_activity") != EDITOR_ACTIVITY
            or raw.get("foreground_activity") != EDITOR_ACTIVITY or raw.get("boot_id") != driver.boot_id
            or not re.fullmatch(r"[0-9a-f]{64}", receipt.get("observer_apk_sha256", ""))
            or receipt.get("observer_apk_sha256") != driver.device.observer_apk_sha256
            or snapshot.observer_apk_sha256 != receipt.get("observer_apk_sha256")
            or source.get("observer_apk_sha256") != receipt.get("observer_apk_sha256")
            or not re.fullmatch(r"[0-9a-f]{32}", receipt.get("request", ""))
            or raw.get("sha256") != digest or source.get("ui_xml_sha256") != digest
            or not _exact(raw.get("host_bounds_ns"), source.get("host_bounds_ns"))
            or not _bounds(source.get("host_bounds_ns"))
            or source["host_bounds_ns"][1] > action["host_bounds_ns"][0]
            or action.get("raw_control_response", {}).get("sha256") != hashlib.sha256(error.raw_control_response.encode()).hexdigest()):
        return False
    try:
        # Rejoin the admitted native result, rather than trusting copied flags.
        native = {}
        for line in error.raw_control_response.splitlines():
            if line.startswith("INSTRUMENTATION_RESULT: ") and "=" in line:
                key, value = line[len("INSTRUMENTATION_RESULT: "):].split("=", 1)
                if key in native:
                    return False
                native[key] = value
        if (len(re.findall(r"^INSTRUMENTATION_CODE:\s*0\s*$", error.raw_control_response, re.MULTILINE)) != 1
                or re.findall(r"^INSTRUMENTATION_CODE:.*$", error.raw_control_response, re.MULTILINE) != ["INSTRUMENTATION_CODE: 0"]
                or any(not _exact(receipt.get(k), v) for k, v in native.items())
                or any(k not in native for k in expected if k not in {
                    "response_admitted", "input_method", "target_role", "target_steps", "requested_text"})
                or not (0 < int(native["device_start_ns"]) <= int(native["device_end_ns"]))):
            return False
        fields = read_fields(snapshot)
        if not _exact(fields, source.get("fields")):
            return False
        actual_body = admit_editor(fields, body["ranges"])
        if any(not _exact(actual_body.get(k), body.get(k)) for k in ("name", "ranges", "texts")):
            return False
        payload = json.loads(base64.b64decode(receipt["request_target_base64"], validate=True))
        nodes = parse_ui(snapshot.raw_xml)
        selector = Selector(package=PACKAGE, resource_id=PACKAGE + ":id/etUpper2",
                            class_name="android.widget.EditText", text=body["texts"]["etUpper2"], visible=True)
        matches = [n for n in nodes if selector.matches(n)]
        if len(matches) != 1:
            return False
        def description(node):
            return {k: node.attributes.get(k, "") for k in ("package", "resource-id", "text", "content-desc", "class", "bounds")}
        context = []
        for suffix in ("etLower1", "etUpper1", "etLower2"):
            guard = Selector(package=PACKAGE, resource_id=PACKAGE + ":id/" + suffix,
                             text=body["texts"][suffix], visible=True)
            found = [n for n in nodes if guard.matches(n)]
            if len(found) != 1:
                return False
            context.append({"selector": {k: v for k, v in vars(guard).items() if v is not None},
                            "description": description(found[0]), "checkable": found[0].checkable, "checked": found[0].checked})
        anchor = matches[0]
        return (isinstance(payload, dict)
            and _exact(payload.get("selector"), {k: v for k, v in vars(selector).items() if v is not None})
            and _exact(payload.get("path"), [description(anchor)])
            and type(payload.get("target_steps")) is int and payload["target_steps"] == 0
            and payload.get("clickable_ancestor") is False and payload.get("checkable_target") is False
            and payload.get("replacement_text") == requested and _exact(payload.get("context"), context)
            and all(payload.get(k) is None for k in ("expected_checked", "guard_steps", "guard", "value", "range", "choice_parent"))
            and action.get("target") == {"resource_id": anchor.resource_id, "text": anchor.text,
                "content_desc": anchor.content_desc, "bounds": list(anchor.bounds)})
    except (KeyError, ValueError, TypeError, IndexError, binascii.Error):
        return False


class SixSlotReplaySession(ReplaySession):
    """Use existing lease/process lifecycle, with its own explicit six-slot lead.

    accepted_capture_replies belongs to the historical two-slot audio lead and
    is deliberately never called by this six-slot readiness implementation.
    """

    def __init__(self, *args, original_model, **kwargs):
        self.original_model = deepcopy(original_model)
        _table(self.original_model["sweepDefinitions"])
        self._six_release_attempted = False
        super().__init__(*args, **kwargs)

    def six_settings(self):
        now = round(self.clock() * 1e9)
        try:
            sweep = find_sweep_baseline(self.events, self.original_model, before_ns=now)
            user = find_user_bytes_baseline(
                self.events, self.original_model, before_ns=now
            )
        except SweepMismatch as exc:
            raise CaptureError(
                "six-slot lead returned contradictory sweep bytes"
            ) from exc
        except (Incomplete, ValueError):
            return None
        expected = {
            0x02: b"v4.1038",
            0x3D: bytes(
                self.original_model[k]
                for k in (
                    "mainVolume",
                    "mutedVolume",
                    "savedMainVolume",
                    "savedMutedVolume",
                )
            ),
            0x23: bytes.fromhex("1261A85DC0228CA080E8"),
        }
        selected = {}
        for event in self.events:
            if (
                event.get("state") != "notification_accepted"
                or event.get("characteristic") != "B2CE"
            ):
                continue
            raw = _packet(event)
            if (
                raw is not None
                and raw[1:3] == bytes.fromhex("D6EA")
                and raw[3] in expected
            ):
                if raw[5:-2] != expected[raw[3]]:
                    raise CaptureError(
                        "six-slot lead returned wrong fixed capability/settings bytes"
                    )
                selected[raw[3]] = event
        if set(selected) != set(expected):
            return None
        return {
            "scope": "six-slot fixture readiness; local acceptance is not DUT acknowledgement",
            "sweeps": sweep,
            "user_bytes": user,
            "other_accepted": selected,
        }

    def paused_ready(self):
        if self.scenario != "jbv1-programming" or self._released:
            raise CaptureError(
                "six-slot readiness requires its own unreleased clear programming scenario"
            )
        problem = self.health_problem()
        if problem:
            raise CaptureError(problem)
        if any(row.get("state") == "stimulus_requested" for row in self.events):
            raise CaptureError("six-slot source began before its owned release")
        transports = [e for e in self.events if e.get("state") == "session_transport"]
        log = self.log_path.read_text(errors="replace")
        return bool(
            transports
            and transports[-1].get("active") is True
            and "reqStartAlertData — alert table enabled" in log
            and "paused" in log
            and any(is_idle_notification(e) for e in self.events)
            and self.six_settings() is not None
        )

    def release_after_idle(self, seconds=3, *, timeout_s=120, pump=None):
        if (
            not math.isfinite(seconds)
            or seconds < 3
            or not math.isfinite(timeout_s)
            or timeout_s <= 0
            or self._six_release_attempted
        ):
            raise ValueError("six-slot lead needs one bounded three-second release")
        deadline = self.clock() + timeout_s
        while self.clock() < deadline:
            if pump:
                pump()
            if self.paused_ready():
                break
            self.sleep(0.05)
        else:
            raise CaptureError(
                "six-slot lead did not reach its actual complete readiness"
            )
        ready = round(self.clock() * 1e9)
        index = len(self.events)
        while self.clock() < ready / 1e9 + seconds:
            if pump:
                pump()
            if not self.paused_ready() or any(
                e.get("state") == "session_transport" and e.get("active") is not True
                for e in self.events[index:]
            ):
                raise CaptureError("six-slot lead lost its live idle owner")
            self.sleep(0.05)
        if pump:
            pump()
        if not self.paused_ready() or self.master_fd is None:
            raise CaptureError("six-slot lead has no final readiness or PTY")
        record = {
            "scope": "six-slot programming readiness",
            "request_before_ns": round(self.clock() * 1e9),
            "settings": self.six_settings(),
            "idle_started_ns": ready,
            "event_start_index": index,
            "write_attempts": 1,
            "transport_outcome": "uncertain",
        }
        path = self.out_dir / "six-slot-release-intent.json"
        with path.open("x") as stream:
            json.dump(record, stream, indent=2)
            stream.flush()
            os.fsync(stream.fileno())
        fd = os.open(self.out_dir, os.O_RDONLY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
        self._six_release_attempted = True
        try:
            record["bytes_written"] = os.write(self.master_fd, b" ")
            if record["bytes_written"] != 1:
                raise CaptureError("six-slot release write was incomplete")
            record["transport_outcome"] = "command_written"
            self._released = True
        finally:
            record["request_after_ns"] = round(self.clock() * 1e9)
            atomic_json(self.out_dir / "six-slot-release-receipt.json", record)
        return record


def _closed(events, end, close):
    if any(
        e.get("state") in RELEVANT
        and (type(e.get("hostMonotonicNs")) is not int or e["hostMonotonicNs"] <= close)
        for e in events[end:]
    ):
        raise Incomplete("six-slot epoch omits observed or unclocked callbacks")


def grade_cf_transition(
    events,
    before,
    action,
    after,
    *,
    original_model,
    enabled,
    baseline_event_index,
    deadline_ns,
    event_end_index,
    closed_ns,
):
    """Separate CF13 setup/off proof; the write epoch cannot absorb this input."""
    result = {
        "check": "jbv1_sweep_write_cf_setup"
        if enabled
        else "jbv1_sweep_write_cf_restoration",
        "result": "INCOMPLETE",
        "notification_acceptance_is_app_ack": False,
    }
    try:
        _table(original_model["sweepDefinitions"])
        target = deepcopy(original_model)
        target["userBytes"][1] = (
            (target["userBytes"][1] & ~8) if enabled else (target["userBytes"][1] | 8)
        )
        if type(enabled) is not bool or _exact(target, original_model):
            raise ValueError("CF leg needs its explicit opposite original state")
        close = min(deadline_ns, closed_ns)
        end = event_end_index
        identity = {
            "session_id": before["session_id"],
            "boot_id": before["boot_id"],
            "package": PACKAGE,
        }
        if (
            _admit([before], **identity)
            or _admit(after, **identity)
            or not _bounds(action.get("host_bounds_ns"))
            or before["host_bounds_ns"][1] > action["host_bounds_ns"][0]
            or action.get("value") is not enabled
            or before.get("fields", {}).get("screen") != "v1"
            or before["fields"].get("connected") is not True
            or before["fields"].get("device_generation") != "GN2"
            or any(
                e.get("observation_backend") != "observer"
                or e.get("observer_apk_sha256") != before.get("observer_apk_sha256")
                for e in after
            )
            or _native_input(
                before,
                action,
                after,
                {k: v for k, v in vars(_cf_selector()).items() if v is not None},
            )
            is None
        ):
            raise Incomplete(
                "CF leg lacks its independent baseline and actual native once-only input"
            )
        _closed(events, end, close)
        baseline = find_user_bytes_baseline(
            events[:end], original_model, before_ns=before["host_bounds_ns"][0]
        )
        if baseline["baseline_event_index"] != baseline_event_index:
            raise Incomplete("CF leg changed its fresh original read anchor")
        commands = _commands(events, baseline_event_index, end, close)
        _queue_order(events, end, close)
        writes = [(i, e) for i, e in commands if e.get("commandID") == 0x13]
        if len(writes) != 1:
            raise Incomplete("CF leg lacks one actual exact write")
        wi, write = writes[0]
        if (
            not _command_valid(write, 0x13, bytes(target["userBytes"]))
            or write["hostMonotonicNs"] < action["host_bounds_ns"][0]
        ):
            raise Incomplete("CF write is wrong, rejected or pre-input")
        for i, e in commands:
            if e.get("commandID") in {
                0x11,
                0x16,
                0x19,
                0x22,
                0x41,
                0x42,
            } and not _command_valid(e, e["commandID"], b""):
                raise Incomplete("CF leg contains a rejected or malformed query")
            if (
                not _exact(e.get("modelState"), original_model if i < wi else target)
                or e.get("commandID") in MUTATIONS
            ):
                raise Incomplete(
                    "CF leg changed a sweep, volume, mode or other nonowned model"
                )
        post = [(i, e) for i, e in commands if i > wi and e.get("commandID") == 0x11]
        returned, status, reason = _returned(
            events,
            wi,
            end,
            post,
            target["userBytes"],
            start_ns=write["hostMonotonicNs"],
            end_ns=close,
        )
        if status:
            raise Incomplete(reason)
        start = max(e["accepted"]["hostMonotonicNs"] for e in returned)
        expected = {"screen": "v1", "connected": True, "device_generation": "GN2"}
        sweep = None
        if enabled:
            sweep = find_sweep_baseline(
                events[:end], target, before_ns=close, after_event_index=wi + 1
            )
            start = max(
                start,
                *(
                    e["accepted"]["hostMonotonicNs"]
                    for e in sweep["definition_readbacks"]
                ),
            )
            expected = {
                "screen": "current_sweeps",
                "current_sweeps": target["sweepDefinitions"],
            }
        app = grade_state(
            after,
            expected,
            **identity,
            start_ns=start,
            deadline_ns=close,
            observed_until_ns=close,
        )
        result.update(
            result=app["result"],
            baseline=baseline,
            upstream_write=write,
            readbacks=returned,
            sweeps=sweep,
            app_readback=app,
        )
        if app.get("reason"):
            result["reason"] = app["reason"]
    except SweepMismatch as exc:
        result.update(result="FAIL", reason=str(exc))
    except Incomplete as exc:
        result["reason"] = str(exc)
    return result


class Navigation(SharedNavigation):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.proof.setdefault("app_lifecycle", [])
        self.current_count = 0

    def dismiss_current(self, label, row):
        if row["fields"].get("current_sweeps_dismissible") is not True:
            raise Incomplete("Current Sweeps has no observed native dismiss control")
        action = self.driver.semantic_click(
            label + "_dismiss_current",
            _selector("btOK", text="OK", class_name="android.widget.Button", clickable=True),
            context=(
                _selector("tvMessageTitle", text="Current Sweeps"),
                _selector("tvMessage", text=row["fields"]["current_sweeps_text"]),
            ),
        )
        self.save()
        return action

    def catalog(self, label, *, cold=False):
        if cold:
            self.cold_main(label)
        row = self.driver.observe(label + "_before_catalog")
        if row["fields"].get("screen") == "current_sweeps":
            action = self.dismiss_current(label, row)
            row = self.wait(
                {"screen": "v1", "connected": True},
                label + "_after_current",
                start_ns=action["host_bounds_ns"][1],
                deadline_ns=time.monotonic_ns() + 25_000_000_000,
            )
        if row["fields"].get("screen") == "sweeps_catalog":
            return row
        if row["fields"].get("screen") == "sweeps_editor":
            action = self.driver.tap(
                label + "_discard_editor",
                Selector(
                    package=PACKAGE,
                    class_name="android.widget.ImageButton",
                    content_desc="Navigate up",
                    visible=True,
                ),
            )
        else:
            action = self.driver.semantic_click(
                label + "_menu",
                _selector(
                    "btOptions"
                    if row["fields"].get("screen") == "main"
                    else "ivSettings",
                    clickable=True,
                ),
            )
            self.save()
            menu = self.wait(
                {"sweeps_menu_visible": True},
                label + "_menu_observed",
                start_ns=action["host_bounds_ns"][1],
                deadline_ns=time.monotonic_ns() + 20_000_000_000,
            )
            action = self.driver.semantic_click(
                label + "_catalog",
                _selector(
                    "tvSweeps", text=menu["fields"]["sweeps_menu_text"], clickable=True
                ),
            )
        self.save()
        return self.wait(
            {"screen": "sweeps_catalog"},
            label + "_catalog_observed",
            start_ns=action["host_bounds_ns"][1],
            deadline_ns=time.monotonic_ns() + 30_000_000_000,
        )

    def editor_open(self, catalog, label):
        rows = _catalog_rows(catalog)
        if sum(row["name"] == OWNED_NAME for row in rows) != 1:
            raise Incomplete("owned generated sweep row is absent or duplicated")
        action = self.driver.semantic_click(
            label + "_editor",
            _selector("tvName", text=OWNED_NAME, class_name="android.widget.TextView"),
            clickable_ancestor=True,
        )
        self.save()
        return self.wait(
            {"screen": "sweeps_editor"},
            label + "_editor_observed",
            start_ns=action["host_bounds_ns"][1],
            deadline_ns=time.monotonic_ns() + 25_000_000_000,
        )

    def editor(self, catalog, label):
        editor = self.editor_open(catalog, label)
        returned = self.catalog(label + "_discard")
        if not _exact(_catalog_rows(returned), _catalog_rows(catalog)):
            raise Incomplete("read-only sweep editor changed catalog metadata")
        return editor, returned

    def inventory(self, label, original, target, *, cold=False):
        before = self.catalog(label + "_before", cold=cold)
        rows = deepcopy(_catalog_rows(before))
        entries = []
        if any(row["name"] == OWNED_NAME for row in rows):
            raise Incomplete("inventory cannot adopt a preexisting generated sweep row")
        for index, row in enumerate(rows):
            action = self.driver.semantic_click(
                label + "_named_" + str(index),
                _selector(
                    "tvName", text=row["name"], class_name="android.widget.TextView"
                ),
                clickable_ancestor=True,
            )
            self.save()
            witness = self.wait(
                {"screen": "sweeps_editor"},
                label + "_body_" + str(index),
                start_ns=action["host_bounds_ns"][1],
                deadline_ns=time.monotonic_ns() + 25_000_000_000,
            )
            entries.append({"catalog_name": row["name"], "witness": deepcopy(witness)})
            after = self.catalog(label + "_discard_" + str(index))
            if not _exact(_catalog_rows(after), rows):
                raise Incomplete(
                    "read-only named sweep editor changed catalog metadata"
                )
        after = self.catalog(label + "_after")
        result = admit_inventory(
            rows, entries, original, target, after_catalog=_catalog_rows(after)
        )
        result["catalog_capture"] = deepcopy(after)
        return result

    def leave_catalog(self, label, *, deadline_ns):
        action = self.driver.tap(
            label + "_resume_v1",
            Selector(
                package=PACKAGE,
                class_name="android.widget.ImageButton",
                content_desc="Navigate up",
                visible=True,
            ),
        )
        self.save()
        start = action["host_bounds_ns"][1]
        first = len(self.driver.observations)
        main = {"screen": "v1", "connected": True}

        def judge(*, deadline_ns, observed_until_ns=None):
            rows = self.driver.observations[first:]
            expected = main
            if rows and rows[-1]["fields"].get("screen") == "current_sweeps":
                expected = {"screen": "current_sweeps", "current_sweeps_dismissible": True}
            return grade_state(
                rows, expected, session_id=self.driver.session_id, boot_id=self.driver.boot_id,
                package=PACKAGE, start_ns=start, deadline_ns=deadline_ns, check=label,
                observed_until_ns=observed_until_ns,
            )

        result = _wait_app(self.runner, self.driver, None, start_ns=start,
                           label=label + "_after_catalog", deadline_ns=deadline_ns, judge=judge)
        self.save()
        _require_pass(result)
        row = result["witness"]
        if row["fields"]["screen"] == "v1":
            return row
        if time.monotonic_ns() + int(self.device.timeout_s * 1e9) >= deadline_ns:
            raise Incomplete("Current Sweeps dismissal cannot fit the original response deadline")
        action = self.dismiss_current(label, row)
        return self.wait(
            main,
            label + "_main",
            start_ns=action["host_bounds_ns"][1],
            deadline_ns=deadline_ns,
        )

    def sweep_baseline(self, label, *, after_event_index, deadline_ns, expected_model):
        def judge(*, deadline_ns, observed_until_ns=None):
            row = self.driver.observations[-1]
            try:
                if (
                    row["fields"].get("screen") != "v1"
                    or row["fields"].get("connected") is not True
                ):
                    raise Incomplete("sweep baseline lacks current positive Main")
                wire = find_sweep_baseline(
                    self.runner.replay.events,
                    expected_model,
                    before_ns=row["host_bounds_ns"][0],
                    after_event_index=after_event_index,
                )
                return {
                    "result": "PASS",
                    "wire": wire,
                    "witness": row,
                    "model": deepcopy(expected_model),
                }
            except SweepMismatch as exc:
                return {"result": "FAIL", "reason": str(exc)}
            except Incomplete as exc:
                return {"result": "INCOMPLETE", "reason": str(exc)}

        result = _wait_app(
            self.runner,
            self.driver,
            None,
            start_ns=time.monotonic_ns(),
            deadline_ns=deadline_ns,
            label=label,
            judge=judge,
        )
        self.save()
        _require_pass(result)
        return result

    def show_current(self, *, deadline_ns):
        # Public owner keeps one bounded gesture/rediscovery pair per declared
        # invocation. Each epoch is retained independently, never overwritten.
        if "current_sweeps_navigation" in self.proof:
            self.proof.setdefault("current_sweeps_navigation_history", []).append(
                deepcopy(self.proof.pop("current_sweeps_navigation"))
            )
        return super().show_current(deadline_ns=deadline_ns)


class Owner(CacheOwner):
    """Own live CF/write epochs; reuse only the established cache Delete path."""

    def __init__(self, runner, navigation, initial, catalog, binding, *, index_flag=0):
        if type(index_flag) is not int or index_flag not in (0, 0x80):
            raise ValueError("unsupported sweep sender index flag")
        self.runner, self.navigation, self.driver = (
            runner,
            navigation,
            navigation.driver,
        )
        self.proof = navigation.proof
        self.original = deepcopy(initial["model"])
        _table(self.original["sweepDefinitions"])
        anchor = runner.replay.events[initial["wire"]["baseline_event_index"]]
        witness = initial["witness"]
        required = (
            "screen",
            "connected",
            "device_generation",
            "app_info",
            "programming_profile_label",
            "mode",
        )
        if (
            not _command_valid(anchor, 0x11, b"")
            or not _exact(anchor.get("modelState"), self.original)
            or not _exact(initial["wire"].get("original_model"), self.original)
            or any(
                key not in witness.get("fields", {})
                or key in witness.get("field_errors", {})
                for key in required
            )
            or witness["fields"]["screen"] != "v1"
            or witness["fields"]["connected"] is not True
            or witness["fields"]["device_generation"] != "GN2"
            or not any(_exact(witness, row) for row in self.driver.observations)
        ):
            raise Incomplete(
                "six-slot owner lacks the original complete wire and independent Main baseline"
            )
        if (
            not self.original["userBytes"][1] & 8
            or self.original["v1Version"] != "4.1038"
            or not _exact(
                self.original["sweepDefinitions"][2:],
                [{"index": i, "lowerMHz": 0, "upperMHz": 0} for i in range(2, 6)],
            )
        ):
            raise Incomplete(
                "six-slot write fixture needs original CF off and four explicit inactive slots"
            )
        preconnect = self.proof.get("upstream_anchor_index")
        if (
            type(preconnect) is not int
            or not 0 <= preconnect <= initial["wire"]["baseline_event_index"]
            or runner.replay.events[preconnect].get("state") != "detector_command"
            or not _exact(
                runner.replay.events[preconnect].get("modelState"), self.original
            )
        ):
            raise Incomplete(
                "six-slot owner lacks the actual original pre-Connect physical-upstream anchor"
            )
        self.path = Path(runner.directory) / RECOVERY_FILE
        if self.path.exists():
            raise Incomplete("six-slot write ownership already exists")
        inventory = self.proof.get("sweep_inventory")
        if not isinstance(inventory, dict):
            raise Incomplete(
                "six-slot owner lacks its read-only original named-body inventory"
            )
        inventory = admit_inventory(
            _catalog_rows(catalog),
            inventory.get("entries"),
            self.original["sweepDefinitions"],
            sweep_write_target(self.original),
            after_catalog=inventory.get("catalog"),
        )
        if any(
            not any(_exact(entry["witness"], row) for row in self.driver.observations)
            for entry in inventory["entries"]
        ):
            raise Incomplete(
                "named sweep inventory is not retained as original Driver observations"
            )
        self.data = {
            "schema": 1,
            "scope": SCOPE,
            "binding": deepcopy(binding),
            "original_model": self.original,
            "baseline": deepcopy(initial),
            "generation": initial["wire"]["transport_generation"],
            "index_flag": index_flag,
            "anchor_index": preconnect,
            "original_catalog": _catalog_baseline(_catalog_rows(catalog)),
            "catalog_baseline": deepcopy(catalog),
            "sweep_inventory": deepcopy(inventory),
            "intents": [],
            "protocol_restoration": "required",
            "cache_cleanup": "required",
            "restoration": "required",
        }
        self.pending_uncommitted = False
        self.save()

    def save(self):
        self.data.update(
            observations=deepcopy(self.driver.observations),
            actions=deepcopy(self.driver.actions),
        )
        atomic_json(self.path, self.data)
        self.proof["sweep_writes"] = deepcopy(self.data)
        self.navigation.save()

    def _save_bound(self, intent):
        action = intent.get("action", {})
        before = intent["before_main"]
        source = _native_input(before, action, self.driver.observations, SAVE_TARGET)
        if source is None:
            receipt = action.get("control_receipt") or {}
            rows = [
                r
                for r in self.driver.observations
                if r.get("source_id") == action.get("source_id")
            ]
            if (
                len(rows) != 1
                or action.get("outcome") != "error"
                or action.get("error_code") != "uncertain_dispatch"
                or receipt.get("response_admitted") is not False
                or "accepted" in receipt
                or "action_attempted" in receipt
                or action.get("input_method") != "semantic_click"
                or action.get("session_id") != self.driver.session_id
                or action.get("boot_id") != self.driver.boot_id
                or action.get("target", {}).get("resource_id")
                != SAVE_TARGET["resource_id"]
            ):
                return False
            source = rows[0]
            raw = action.get("raw_source") or {}
            if (
                source.get("observer_apk_sha256") != before.get("observer_apk_sha256")
                or receipt.get("observer_apk_sha256")
                != source.get("observer_apk_sha256")
                or raw.get("sha256") != source.get("ui_xml_sha256")
                or raw.get("host_bounds_ns") != source.get("host_bounds_ns")
                or raw.get("boot_id") != source.get("boot_id")
                or raw.get("foreground_activity") != source.get("foreground_activity")
                or not _bounds(action.get("host_bounds_ns"))
                or source["host_bounds_ns"][1] > action["host_bounds_ns"][0]
            ):
                return False
            try:
                payload = json.loads(
                    base64.b64decode(receipt["request_target_base64"], validate=True)
                )
                path = payload["path"]
                if (
                    not _exact(payload["selector"], SAVE_TARGET)
                    or payload["target_steps"] != 0
                    or len(path) != 1
                    or any(
                        path[0].get(k) != v
                        for k, v in (
                            ("package", PACKAGE),
                            ("resource-id", SAVE_TARGET["resource_id"]),
                            ("class", "android.widget.Button"),
                            ("text", "SAVE"),
                        )
                    )
                ):
                    return False
            except (ValueError, KeyError, TypeError):
                return False
        try:
            if source.get("foreground_activity") != EDITOR_ACTIVITY:
                return False
            body = admit_editor(source["fields"], intent["target_sweeps"])
            if body["name"] != OWNED_EDITOR_NAME:
                return False
        except Incomplete:
            return False
        return True

    def current(self, events=None):
        if events is None:
            _pump(self.runner)
            events = self.runner.replay.events
        anchor = events[self.data["anchor_index"]]
        model = deepcopy(self.original)
        index_flag = self.data.get("index_flag", 0)
        if type(index_flag) is not int or index_flag not in (0, 0x80):
            raise Incomplete("sweep source has an unselected sender index flag")
        sequence = anchor["commandSequence"]
        when = anchor["hostMonotonicNs"]
        positions = {}
        pending = False
        for index, row in enumerate(
            events[self.data["anchor_index"] + 1 :], self.data["anchor_index"] + 1
        ):
            if (
                row.get("state") == "session_transport"
                and row.get("active") is not True
            ):
                raise Incomplete("six-slot upstream retired before normal stop")
            if row.get("state") != "detector_command":
                continue
            if (
                type(row.get("hostMonotonicNs")) is not int
                or row["hostMonotonicNs"] < when
                or type(row.get("commandSequence")) is not int
                or row["commandSequence"] != sequence + 1
                or type(row.get("transportGeneration")) is not int
                or row["transportGeneration"] != self.data["generation"]
            ):
                raise Incomplete(
                    "six-slot source clocks, generation or callback sequence changed"
                )
            ident = row.get("commandID")
            if ident in {0x13, 0x15}:
                candidates = []
                for intent in self.data["intents"]:
                    action = intent.get("action", {})
                    later = [
                        i["event_start_index"]
                        for i in self.data["intents"]
                        if i["id"] > intent["id"]
                    ]
                    if (
                        index < intent["event_start_index"]
                        or later
                        and index >= min(later)
                        or not _bounds(action.get("host_bounds_ns"))
                        or not action["host_bounds_ns"][0]
                        <= row["hostMonotonicNs"]
                        <= intent["deadline_ns"]
                    ):
                        continue
                    if (
                        ident == 0x13
                        and intent["kind"] == "cf"
                        and self._owned_request(action)
                    ):
                        if pending:
                            raise Incomplete(
                                "CF restoration cannot abandon an owned uncommitted sweep batch"
                            )
                        wanted = {
                            **deepcopy(model),
                            "userBytes": deepcopy(intent["target_user_bytes"]),
                        }
                        if _exact(model, intent["before_model"]) and _command_valid(
                            row, 0x13, bytes(wanted["userBytes"])
                        ):
                            candidates.append((intent, wanted))
                    if (
                        ident == 0x15
                        and intent["kind"] == "write"
                        and self._save_bound(intent)
                    ):
                        position = positions.get(intent["id"], 0)
                        if position >= 6:
                            continue
                        value = intent["target_sweeps"][position]
                        data = bytes(
                            [
                                index_flag | position | (0x40 if position == 5 else 0),
                                value["upperMHz"] >> 8,
                                value["upperMHz"] & 255,
                                value["lowerMHz"] >> 8,
                                value["lowerMHz"] & 255,
                            ]
                        )
                        if _command_valid(row, 0x15, data):
                            wanted = deepcopy(model)
                            if position == 5:
                                wanted["sweepDefinitions"] = deepcopy(
                                    intent["target_sweeps"]
                                )
                            candidates.append((intent, wanted))
                if len(candidates) != 1:
                    raise Incomplete(
                        "six-slot recovery refuses an unowned/repeated/malformed write"
                    )
                intent, model = candidates[0]
                if ident == 0x15:
                    positions[intent["id"]] = positions.get(intent["id"], 0) + 1
                    pending = positions[intent["id"]] != 6
            elif ident in MUTATIONS:
                raise Incomplete("six-slot recipe refuses another detector mutation")
            if not _exact(row.get("modelState"), model):
                raise Incomplete("six-slot source changed a nonowned model field")
            sequence, when = row["commandSequence"], row["hostMonotonicNs"]
        self.pending_uncommitted = pending
        self.batch_positions = positions
        return model

    def _intent(self, kind, before_model, **extra):
        pending = time.monotonic_ns()
        intent = {
            "id": len(self.data["intents"]) + 1,
            "kind": kind,
            "before_model": deepcopy(before_model),
            "event_start_index": len(self.runner.replay.events),
            "pending_ns": pending,
            "deadline_ns": pending + 90_000_000_000,
            "status": "intent_recorded",
            **deepcopy(extra),
        }
        self.data["intents"].append(intent)
        self.data.update(protocol_restoration="required", restoration="required")
        self.save()
        return intent

    def _capture_action(self, intent, call):
        count = len(self.driver.actions)
        try:
            intent["action"] = deepcopy(call())
            self.save()
        except BaseException:
            if len(self.driver.actions) > count:
                intent["action"] = deepcopy(self.driver.actions[count])
            intent["status"] = "not_verified"
            self.save()
            raise
        return intent["action"]

    def cf(self, enabled):
        model = self.current()
        target = deepcopy(model["userBytes"])
        target[1] = (target[1] & ~8) if enabled else (target[1] | 8)
        if target == model["userBytes"]:
            raise Incomplete("CF input has no actual opposite source state")
        if any(
            i["kind"] == "cf" and i["enabled"] is enabled for i in self.data["intents"]
        ):
            raise Incomplete("CF input was already attempted; no retry")
        deadline = time.monotonic_ns() + 90_000_000_000
        main = self.navigation.reconnect(
            "cf_transition_baseline", deadline_ns=deadline, expected_model=model
        )
        self.navigation.open_quick(main["witness"], deadline_ns=deadline)
        intent = self._intent(
            "cf",
            model,
            enabled=enabled,
            target_user_bytes=target,
            before_main=main["witness"],
            baseline=main["wire"],
        )
        action = self._capture_action(
            intent,
            lambda: self.driver.semantic_click(
                "owned_cf_transition", _cf_selector(), value=enabled
            ),
        )
        expected = {**deepcopy(model), "userBytes": target}
        while time.monotonic_ns() < intent["deadline_ns"]:
            if _exact(self.current(), expected):
                break
            self.runner.wait(0.05)
        else:
            raise Incomplete(
                "CF transition produced no actual owned13 before its original deadline"
            )
        read = self.navigation.reconnect(
            "cf_transition_readback",
            deadline_ns=intent["deadline_ns"],
            expected_model=expected,
        )
        if enabled:
            self.navigation.show_current(deadline_ns=intent["deadline_ns"])
        _pump(self.runner)
        intent.update(
            closed_ns=time.monotonic_ns(),
            event_end_index=len(self.runner.replay.events),
        )
        result = grade_cf_transition(
            self.runner.replay.events,
            intent["before_main"],
            action,
            self.driver.observations,
            original_model=model,
            enabled=enabled,
            baseline_event_index=intent["baseline"]["baseline_event_index"],
            deadline_ns=intent["deadline_ns"],
            event_end_index=intent["event_end_index"],
            closed_ns=intent["closed_ns"],
        )
        intent.update(
            result=result,
            status="verified" if result["result"] == "PASS" else "not_verified",
        )
        self.save()
        _require_pass(result)
        return read

    def _set_upper(self, intent, editor, body, target):
        if "text_input_admission" in intent:
            raise Incomplete("SET_TEXT intent has already consumed its input admission")
        admission = {"original_deadline_ns": intent["deadline_ns"], "attempts": [], "refresh_used": False}
        intent["text_input_admission"] = admission
        original = deepcopy(body)
        row = editor
        for attempt in range(2):
            body = admit_editor(row["fields"], original["ranges"])
            if any(not _exact(body.get(k), original.get(k)) for k in ("name", "ranges", "texts")):
                raise Incomplete("SET_TEXT readmission changed the owned complete editor body")
            if not _exact(self.current(), intent["before_model"]) or any(
                    e.get("state") == "detector_command" and e.get("commandID") == 0x15
                    for e in self.runner.replay.events[intent["event_start_index"]:]):
                raise Incomplete("SET_TEXT readmission observed a source mutation or sweep write")
            # Each SDK invocation includes its own fresh preflight and timeout;
            # neither invocation can extend the original write window.
            if time.monotonic_ns() + int(self.driver.device.timeout_s * 1e9) >= intent["deadline_ns"]:
                raise Incomplete("SET_TEXT controller cannot fit the original write deadline")
            count = len(self.driver.actions)
            admission["attempts"].append({"source_id": row["source_id"], "action_index": count})
            intent["text_input_intent"] = {"source_id": row["source_id"], "original_body": deepcopy(body),
                                           "target_sweeps": deepcopy(target)}
            self.save()
            if time.monotonic_ns() + int(self.driver.device.timeout_s * 1e9) >= intent["deadline_ns"]:
                raise Incomplete("SET_TEXT durable intent exhausted the original controller budget")
            try:
                action = EditorNavigation(self.driver).set_upper(body, target)
            except BaseException as exc:
                actions = self.driver.actions[count:]
                if actions:
                    admission["attempts"][-1]["action"] = deepcopy(actions[0])
                    intent["text_action"] = deepcopy(actions[0])
                self.save()
                if (attempt or len(actions) != 1
                        or not _zero_input_set_text_refusal(exc, actions[0], self.driver, body, target)
                        or actions[0]["host_bounds_ns"][1] > intent["deadline_ns"]):
                    raise
                admission.update(refresh_used=True, first_refusal=deepcopy(actions[0]))
                self.save()
                row = self.driver.observe("sweep_set_text_zero_input_refresh", deadline_ns=intent["deadline_ns"])
                if (not _bounds(row.get("host_bounds_ns"))
                        or row["host_bounds_ns"][0] < actions[0]["host_bounds_ns"][1]
                        or row["host_bounds_ns"][1] > intent["deadline_ns"]
                        or row.get("source_id") == actions[0].get("source_id")
                        or row.get("session_id") != self.driver.session_id or row.get("boot_id") != self.driver.boot_id
                        or row.get("foreground_activity") != EDITOR_ACTIVITY
                        or row.get("observer_apk_sha256") != actions[0]["control_receipt"]["observer_apk_sha256"]
                        or not _exact(self.current(), intent["before_model"])):
                    raise Incomplete("SET_TEXT refresh is stale, late, changed or from another Android identity")
                raw_path = self.driver.directory / row.get("ui_xml_path", "")
                raw_xml = raw_path.read_bytes()
                if (hashlib.sha256(raw_xml).hexdigest() != row.get("ui_xml_sha256")
                        or not _exact(read_fields(SimpleNamespace(raw_xml=raw_xml,
                            foreground_activity=EDITOR_ACTIVITY)), row.get("fields"))):
                    raise Incomplete("SET_TEXT refresh no longer rejoins its original raw editor source")
                admission["refresh"] = deepcopy(row)
                self.save()
                continue
            intent["text_action"] = deepcopy(action)
            admission["attempts"][-1]["action"] = deepcopy(action)
            self.save()
            if not _bounds(action.get("host_bounds_ns")) or action["host_bounds_ns"][1] > intent["deadline_ns"]:
                raise Incomplete("SET_TEXT completed outside the original write deadline")
            return action
        raise Incomplete("SET_TEXT has exhausted its one zero-input readmission")

    def write(self, target_sweeps, *, restoring=False, cleanup_only=False):
        model = self.current()
        target = _table(target_sweeps)
        if model["userBytes"][1] & 8:
            raise Incomplete("sweep write requires its owned CF-enabled source")
        if restoring and not _exact(target, self.original["sweepDefinitions"]):
            raise Incomplete("sweep compensation may target only all original slots")
        if restoring and any(
            i["kind"] == "write" and i.get("restoring") for i in self.data["intents"]
        ):
            raise Incomplete("original sweep batch already attempted; no retry")
        deadline = time.monotonic_ns() + 90_000_000_000
        main = self.navigation.reconnect(
            "sweep_write_baseline", deadline_ns=deadline, expected_model=model
        )
        # Fresh startup19/20+16/all17, not merely the cached Current Sweeps dialog.
        main = self.navigation.sweep_baseline(
            "sweep_write_complete_baseline",
            after_event_index=main["wire"]["baseline_event_index"],
            deadline_ns=deadline,
            expected_model=model,
        )
        sweep = main["wire"]
        catalog = self.navigation.catalog("sweep_write_catalog")
        if not _exact(
            [r for r in _catalog_rows(catalog) if r["name"] != OWNED_NAME],
            self.data["original_catalog"],
        ):
            raise Incomplete("sweep write found an unrelated catalog change")
        editor = self.navigation.editor_open(catalog, "sweep_write")
        body = editor["fields"]["sweep_editor"]
        known = [
            model["sweepDefinitions"],
            self.original["sweepDefinitions"],
            *(
                i["target_sweeps"]
                for i in self.data["intents"]
                if i["kind"] == "write" and self._save_bound(i)
            ),
        ]
        if body["name"] != OWNED_EDITOR_NAME or not any(
            _exact(body["ranges"], v) for v in known
        ):
            raise Incomplete(
                "sweep editor is neither original nor an actual owned saved effect"
            )
        intent = self._intent(
            "write",
            model,
            target_sweeps=target,
            before_main=main["witness"],
            baseline=sweep,
            restoring=restoring,
            cleanup_only=cleanup_only,
            editor_before=editor,
            deadline_ns=deadline,
        )
        if not _exact(body["ranges"], target):
            self._set_upper(intent, editor, body, target)
            staged = self.navigation.wait(
                {
                    "screen": "sweeps_editor",
                    "sweep_ranges": target,
                    "sweep_name": OWNED_EDITOR_NAME,
                },
                "sweep_text_readback",
                start_ns=intent["text_action"]["host_bounds_ns"][1],
                deadline_ns=intent["deadline_ns"],
            )
            body = admit_editor(staged["fields"], target)
        else:
            body = admit_editor(editor["fields"], target)
        action = self._capture_action(
            intent, lambda: EditorNavigation(self.driver).save(body)
        )
        saved = self.navigation.wait(
            {"screen": "sweeps_catalog"},
            "owned_sweep_saved",
            start_ns=action["host_bounds_ns"][1],
            deadline_ns=intent["deadline_ns"],
        )
        if not _exact(
            [r for r in _catalog_rows(saved) if r["name"] != OWNED_NAME],
            self.data["original_catalog"],
        ):
            raise Incomplete("sweep Save changed an unrelated catalog row")
        self.navigation.leave_catalog(
            "dispatch_owned_sweeps", deadline_ns=intent["deadline_ns"]
        )
        expected = {**deepcopy(model), "sweepDefinitions": target}
        while time.monotonic_ns() < intent["deadline_ns"]:
            actual = self.current()
            commits = [
                e
                for e in self.runner.replay.events[intent["event_start_index"] :]
                if e.get("state") == "notification_accepted"
                and (raw := _packet(e)) is not None
                and raw[1:4] == bytes.fromhex("D6EA21")
                and raw[5:-2] == b"\0"
            ]
            if (
                _exact(actual, expected)
                and self.batch_positions.get(intent["id"]) == 6
                and not self.pending_uncommitted
                and commits
            ):
                break
            self.runner.wait(0.05)
        else:
            raise Incomplete(
                "owned sweep Save lacks a full completed batch and accepted success before cold read"
            )
        read = self.navigation.reconnect(
            "owned_sweep_fresh_read",
            deadline_ns=intent["deadline_ns"],
            expected_model=expected,
        )
        table = self.navigation.show_current(deadline_ns=intent["deadline_ns"])
        _pump(self.runner)
        intent.update(
            closed_ns=time.monotonic_ns(),
            event_end_index=len(self.runner.replay.events),
        )
        if cleanup_only:
            commands = _commands(
                self.runner.replay.events,
                sweep["baseline_event_index"],
                intent["event_end_index"],
                intent["closed_ns"],
            )
            replies = _replies(
                self.runner.replay.events,
                sweep["baseline_event_index"],
                intent["event_end_index"],
                intent["closed_ns"],
                commands,
            )
            commits = [e for e in replies if e["packet_id"] == 0x21]
            writes = [(i, e) for i, e in commands if e.get("commandID") == 0x15]
            if (
                len(writes) != 6
                or len(commits) != 1
                or commits[0]["data"] != [0]
                or not _exact(self.current(), expected)
            ):
                raise Incomplete(
                    "cleanup-only original batch lacks its exact full commit"
                )
            post = [
                (i, e)
                for i, e in commands
                if e.get("commandID") == 0x16 and i > commits[0]["event_index"]
            ]
            if not post:
                raise Incomplete(
                    "cleanup-only original batch lacks postcommit definitions read"
                )
            definitions = []
            for qi, _ in post:
                definitions.extend(_definitions(replies, qi, target))
            latest = max(e["accepted"]["hostMonotonicNs"] for e in definitions)
            if (
                not _exact(table["fields"].get("current_sweeps"), target)
                or table["host_bounds_ns"][0] < latest
            ):
                raise Incomplete(
                    "cleanup-only batch lacks its fresh independent original app table"
                )
            result = {
                "result": "INCOMPLETE",
                "reason": "cleanup-only batch cannot qualify the original write",
                "preservation": "verified",
            }
        else:
            result = grade_sweep_write(
                self.runner.replay.events,
                main["witness"],
                action,
                self.driver.observations,
                original_model=model,
                expected_sweeps=target,
                index_flag=self.data.get("index_flag", 0),
                baseline_event_index=sweep["baseline_event_index"],
                deadline_ns=intent["deadline_ns"],
                input_target=SAVE_TARGET,
                event_end_index=intent["event_end_index"],
                observed_until_ns=intent["closed_ns"],
            )
        intent.update(
            result=result,
            status="preservation_verified"
            if cleanup_only
            else "verified"
            if result["result"] == "PASS"
            else "not_verified",
        )
        self.save()
        if not cleanup_only:
            _require_pass(result)
        return read

    def restore_live(self):
        model = self.current()
        writes = [i for i in self.data["intents"] if i["kind"] == "write"]
        stored_changed = False
        if writes:
            catalog = self.navigation.catalog("restoration_cache_body")
            editor, returned = self.navigation.editor(catalog, "restoration_cache_body")
            body = editor["fields"]["sweep_editor"]
            known = [
                self.original["sweepDefinitions"],
                *(i["target_sweeps"] for i in writes if self._save_bound(i)),
            ]
            if not any(_exact(body["ranges"], v) for v in known):
                raise Incomplete("stored sweep body is unowned during recovery")
            stored_changed = not _exact(
                body["ranges"], self.original["sweepDefinitions"]
            )
        if writes and (
            not _exact(model["sweepDefinitions"], self.original["sweepDefinitions"])
            or self.pending_uncommitted
            or stored_changed
        ):
            self.write(
                self.original["sweepDefinitions"],
                restoring=True,
                cleanup_only=_exact(
                    model["sweepDefinitions"], self.original["sweepDefinitions"]
                ),
            )
            model = self.current()
        if model["userBytes"] != self.original["userBytes"]:
            self.cf(False)
            model = self.current()
        if not _exact(model, self.original) or self.pending_uncommitted:
            raise Incomplete("six-slot source is not fully original")
        read = self.navigation.reconnect(
            "final_six_slot_original_read",
            deadline_ns=time.monotonic_ns() + 90_000_000_000,
            expected_model=self.original,
        )
        original_fields = self.data["baseline"]["witness"]["fields"]
        actual = read["witness"]["fields"]
        if any(
            key not in actual or not _exact(actual[key], original_fields[key])
            for key in (
                "screen",
                "connected",
                "device_generation",
                "app_info",
                "programming_profile_label",
                "mode",
            )
        ):
            raise Incomplete(
                "six-slot restoration Main metadata/mode/profile did not return to the actual original"
            )
        self.data.update(
            protocol_restoration="verified", restoration_readback=deepcopy(read)
        )
        self.save()

    def cleanup_cache(self):
        # Existing tested Delete/confirmation ownership is reused with this run's
        # explicit six original rows. Its parser never truncates these rows.
        if self.data.get("cache_cleanup") == "verified":
            return self.data["cache_result"]
        if (
            self.data.get("protocol_restoration") != "verified"
            or not self.data.get("source_finished")
            or self.runner.replay is not None
        ):
            raise Incomplete(
                "offline cache restart requires the restored model and stopped owned source"
            )
        if self.data.get("delete_navigation") or self.data.get("delete_confirmation"):
            raise Incomplete(
                "earlier Delete navigation is unresolved; offline restart must not dismiss it"
            )
        restart = self.data.get("cache_offline_restart")
        if restart is not None and restart.get("status") != "verified":
            raise Incomplete(
                "offline cache restart was already attempted; process input is not repeated"
            )
        try:
            if restart is None:
                restart = {
                    "status": "intent_recorded",
                    "pending_ns": time.monotonic_ns(),
                    "attempts": 1,
                }
                self.data["cache_offline_restart"] = restart
                self.save()
                try:
                    restart["main"] = deepcopy(
                        self.navigation.cold_main("sweep_write_cache_offline")
                    )
                except BaseException as exc:
                    restart.update(status="unverified", error=type(exc).__name__)
                    self.save()
                    raise
                restart.update(status="verified", completed_ns=time.monotonic_ns())
                self.save()
            result = super().cleanup_cache()
            inventory = self.navigation.inventory(
                "final_named_sweep_inventory",
                self.original["sweepDefinitions"],
                sweep_write_target(self.original),
                cold=True,
            )
            result["named_inventory"] = verify_inventory(
                self.data["sweep_inventory"], inventory
            )
            result["evidence"] = RECOVERY_FILE
            self.data["cache_result"] = result
            self.save()
            return result
        except BaseException:
            self.data.update(cache_cleanup="unverified", restoration="unverified")
            self.save()
            raise

    def seal_final(self, replay_sha256):
        """Rejoin immutable pre-stop source with original per-input clocks."""
        path = Path(self.runner.directory) / "jbv1/replay/behavior_replay_result.json"
        try:
            if self.runner.replay is not None or path.is_symlink():
                raise Incomplete("six-slot final source is not stopped and immutable")
            raw = path.read_bytes()
            recorded = self.data.get("source_finished", {}).get("replay_sha256")
            if (
                hashlib.sha256(raw).hexdigest() != replay_sha256
                or self.proof.get("replay_sha256") != replay_sha256
                or recorded is not None
                and recorded != replay_sha256
            ):
                raise Incomplete(
                    "six-slot final source is not the original drained hash-bound artifact"
                )
            from jbv1_fixture import admit_model_copy
            from jbv1_sweep_write_recipe import load_detector_model
            admit_model_copy(self.runner.directory, "jbv1-sweep-writes", self.original, loader=load_detector_model)
            fixture_copy = Path(self.runner.directory) / "jbv1-sweep-writes-model.json"
            fixture_sha = self.proof.get("fixture_source", {}).get(
                "selected_model_sha256"
            )
            if (
                fixture_copy.is_symlink()
                or hashlib.sha256(fixture_copy.read_bytes()).hexdigest() != fixture_sha
                or not _exact(json.loads(fixture_copy.read_bytes()), self.original)
            ):
                raise Incomplete("immutable six-slot original model copy changed")
            final = json.loads(raw)
            events = final["events"]
            stops = [i for i, e in enumerate(events) if e.get("state") == "stopping"]
            if (
                len(stops) != 1
                or final.get("graceful_stop_confirmed") is not True
                or final.get("returncode") != 0
                or events[-1].get("state") != "stopped"
                or sum(e.get("state") == "stopped" for e in events) != 1
                or events[stops[0]].get("sessionTransportActive") is not True
                or any(
                    e.get("state") in RELEVANT - {"session_transport"}
                    for e in events[stops[0] + 1 :]
                )
                or not _exact(self.current(events[: stops[0]]), self.original)
                or self.pending_uncommitted
            ):
                raise Incomplete(
                    "six-slot final history did not retain original live ownership and complete restoration"
                )
            for row in self.driver.observations:
                name = row["ui_xml_path"]
                if not isinstance(name, str) or Path(name).name != name:
                    raise Incomplete("six-slot UI source path changed")
                source = self.driver.directory / name
                xml = source.read_bytes()
                if (
                    source.is_symlink()
                    or hashlib.sha256(xml).hexdigest() != row["ui_xml_sha256"]
                ):
                    raise Incomplete("six-slot raw UI source changed")
                projected = read_fields(
                    SimpleNamespace(
                        raw_xml=xml,
                        nodes=parse_ui(xml),
                        foreground_activity=row["foreground_activity"],
                    )
                )
                if not _exact(projected, row["fields"]):
                    raise Incomplete(
                        "six-slot projection differs from original raw XML"
                    )
        except BaseException:
            self.data.update(
                protocol_restoration="unverified",
                restoration="unverified",
                qualification="unverified",
            )
            self.save()
            raise
        stop = stops[0]
        self.data["source_finished"] = {
            "replay_sha256": replay_sha256,
            "pre_stopping_end_index": stop,
            "graceful_stop_confirmed": True,
            "original_full_model_verified": True,
            "fixture_sha256": fixture_sha,
        }
        results = []
        for intent in self.data["intents"]:
            if (
                intent.get("status") != "verified"
                or intent.get("result", {}).get("result") != "PASS"
            ):
                intent["sealed_result"] = {
                    "result": "INCOMPLETE",
                    "reason": "original live transaction was not qualified; sealing cannot promote it",
                }
                results.append(intent["sealed_result"])
                continue
            close = min(intent["closed_ns"], intent["deadline_ns"])
            relevant = [
                i
                for i, e in enumerate(events[:stop])
                if e.get("state") in RELEVANT
                and type(e.get("hostMonotonicNs")) is int
                and e["hostMonotonicNs"] <= close
            ]
            if not relevant:
                raise Incomplete(
                    "six-slot closed epoch has no actual original source prefix"
                )
            end = max(relevant) + 1
            intent["provisional_boundary"] = {
                "event_end_index": intent["event_end_index"],
                "closed_ns": intent["closed_ns"],
                "result": deepcopy(intent["result"]),
            }
            intent["sealed_end_index"] = end
            if intent["kind"] == "cf":
                result = grade_cf_transition(
                    events[:stop],
                    intent["before_main"],
                    intent["action"],
                    self.driver.observations,
                    original_model=intent["before_model"],
                    enabled=intent["enabled"],
                    baseline_event_index=intent["baseline"]["baseline_event_index"],
                    deadline_ns=intent["deadline_ns"],
                    event_end_index=end,
                    closed_ns=intent["closed_ns"],
                )
            else:
                result = grade_sweep_write(
                    events[:stop],
                    intent["before_main"],
                    intent["action"],
                    self.driver.observations,
                    original_model=intent["before_model"],
                    expected_sweeps=intent["target_sweeps"],
                    index_flag=self.data.get("index_flag", 0),
                    baseline_event_index=intent["baseline"]["baseline_event_index"],
                    deadline_ns=intent["deadline_ns"],
                    input_target=SAVE_TARGET,
                    event_end_index=end,
                    observed_until_ns=intent["closed_ns"],
                )
            intent["sealed_result"] = result
            results.append(result)
        shape = [
            (i["kind"], i.get("enabled"), i.get("restoring", False))
            for i in self.data["intents"]
        ]
        expected = [
            ("cf", True, False),
            ("write", None, False),
            ("write", None, True),
            ("cf", False, False),
        ]
        self.data["qualification"] = (
            "verified"
            if shape == expected
            and len(results) == 4
            and all(r["result"] == "PASS" for r in results)
            else "unverified"
        )
        self.save()
        return results
