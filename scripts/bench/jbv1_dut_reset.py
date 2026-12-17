"""One owned native-USB DUT reset with an unchanged, continuously running source."""
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import re
import time

import jbv1 as j
import jbv1_live_interruption as app
from android import AndroidDevice, parse_ui
from behavior_capture import ReplaySession, RecordedFrames, jbv1_scenario
from behavior_state import (BehaviorFailure, Incomplete, RecoveryJournal, atomic_json,
                            differences, semantic_snapshot, validate_snapshot)
from jbv1_programming_contract import MUTATIONS, _command_valid
from run_window import native_usb_reset_strategy, parse_runtime_boot_identity
from usb_profiles import TransportError

OWNER = "jbv1-dut-reset-recovery.json"
STARTUP = "jbv1-dut-reset-startup.json"
PROOF = "jbv1/dut-reset.json"
BOOT = "jbv1_dut_reset_boot"
SOURCE = "jbv1_dut_reset_source"
FRESH = "jbv1_dut_reset_fresh_warning"
PHYSICAL = "jbv1_dut_reset_physical_warning"
SETTINGS = "jbv1_dut_reset_settings"
CHECKS = {BOOT, SOURCE, FRESH, PHYSICAL, SETTINGS, "jbv1_android_restoration"}


def collection_checks(*, evidence_only=False):
    names = (BOOT, SOURCE, SETTINGS) if evidence_only else (BOOT, SOURCE, FRESH, SETTINGS)
    return [{"check": name, "result": "PASS"} for name in names]


def physical_check(result, windows):
    return [{"check": PHYSICAL, "result": result, "windows": windows}]


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def non_target_version_probe(event):
    """Canonical empty version query to a defined non-detector destination.

    ESP3.016 Table3.4 and official DeviceId define accessory IDs00..07.
    D8 broadcast and detector D9/DA are excluded. The SDK RequestVersion
    accepts a caller-selected destination with V1connection origin ID06.
    This is a modeled rejection record, not a response/delivery observation
    or evidence that the installed app enumerates every defined destination.
    """
    try:
        raw = bytes.fromhex(event.get("commandHex", ""))
    except (TypeError, ValueError):
        return False
    return (len(raw) == 7 and raw[0] == 0xAA and raw[-1] == 0xAB
            and 0xD0 <= raw[1] <= 0xD7 and raw[2:5] == bytes((0xE6, 0x01, 0x01))
            and raw[-2] == sum(raw[:-2]) % 256 and event.get("commandHex") == raw.hex().upper()
            and type(event.get("commandID")) is int and event["commandID"] == 0x01
            and event.get("payloadHex") == ""
            and event.get("accepted") is False and event.get("rejectionReason") == "invalidRequestHeader")


def source_history(events, original, reset=None, *, final=False):
    """Only this case admits one selected retirement/rejoin; ordinary guards stay strict."""
    commands = [(n, e) for n, e in enumerate(events) if e.get("state") == "detector_command"]
    if not commands:
        raise Incomplete("reset source has no actual complete model callback")
    first, initial = commands[0]
    old = initial.get("transportGeneration")
    if type(old) is not int or old < 0:
        raise Incomplete("reset source lacks a typed initial transport generation")
    boundary = len(events)
    if final:
        stops = [(n, e) for n, e in enumerate(events) if e.get("state") == "stopping"]
        if (len(stops) != 1 or stops[0][1].get("sessionTransportActive") is not True
                or [n for n, e in enumerate(events) if e.get("state") == "stopped"] != [len(events)-1]):
            raise Incomplete("reset source lacks its unique active native terminal boundary")
        boundary = stops[0][0]
    edges = [(n, e.get("active")) for n, e in enumerate(events[first:boundary], first)
             if e.get("state") == "session_transport"]
    if any(type(active) is not bool for _, active in edges):
        raise Incomplete("reset source has an untyped transport edge")
    if reset is None:
        if any(active is False for _, active in edges):
            raise Incomplete("upstream retired before the selected reset intent")
        outage = None
    else:
        if (type(reset.get("before_event_count")) is not int
                or not first <= reset["before_event_count"] <= len(events)
                or not j._bounds([reset.get("request_before_ns"), reset.get("request_after_ns")])):
            raise Incomplete("reset intent lacks its actual lexical and host bounds")
        # State emitter reports only changes; ignore the initial active event.
        changed = [(n, value) for n, value in edges if n >= reset["before_event_count"]]
        if any(value is False and n < reset["before_event_count"] for n, value in edges):
            raise Incomplete("upstream retired before the owned reset")
        if [value for _, value in changed] not in ([], [False], [False, True]):
            raise Incomplete("reset source has an extra or reversed transport outage")
        outage = changed
    previous_seq, previous_time, current = 0, 0, old
    non_target = []
    new_first = None
    for n, event in commands:
        seq, when, gen = (event.get(k) for k in ("commandSequence", "hostMonotonicNs", "transportGeneration"))
        if (n >= boundary or type(seq) is not int or seq != previous_seq+1
                or type(when) is not int or when < previous_time or type(gen) is not int):
            raise Incomplete("reset source callback sequence, time or native stop boundary changed")
        if gen != current:
            if (current != old or gen != old+1 or not outage or len(outage) != 2
                    or n <= outage[1][0] or when < reset["request_before_ns"]):
                raise Incomplete("callback generation does not rejoin the single selected outage")
            current, new_first = gen, n
        if outage and outage[0][0] < n <= (outage[1][0] if len(outage) == 2 else boundary):
            raise Incomplete("a detector callback crossed the observed inactive transport")
        ident = event.get("commandID")
        if ident == 0x33:
            if not _command_valid(event, 0x33, b""):
                raise Incomplete("reset initialization display-on command is not canonical")
        elif ident in MUTATIONS or ident == 0x13:
            raise BehaviorFailure("reset/reconnect caused an unexpected detector write")
        if event.get("accepted") is not True:
            if not non_target_version_probe(event):
                raise Incomplete("modeled-V1, unknown or malformed request rejection remains unqualified")
            non_target.append({"event_index": n, "commandSequence": seq,
                "transportGeneration": gen, "hostMonotonicNs": when,
                "commandHex": event["commandHex"], "rejectionReason": event["rejectionReason"],
                "destination_id": int(event["commandHex"][2:4], 16) - 0xD0,
                "scope": "unchanged defined non-target rejection only; no response, delivery or startup-enumeration claim"})
        else:
            try:
                data = bytes.fromhex(event.get("payloadHex", ""))
            except (TypeError, ValueError):
                raise Incomplete("accepted detector request has malformed payload evidence") from None
            if event.get("rejectionReason") is not None or not _command_valid(event, ident, data):
                raise Incomplete("accepted request is not a canonical modeled-detector command")
        if not j._same(event.get("modelState"), original):
            raise BehaviorFailure("reset source changed a current, saved or unrelated model field")
        previous_seq, previous_time = seq, when
    for n, event in enumerate(events):
        if event.get("state") in ("notification_dropped", "notification_skipped"):
            if reset is None or not reset["before_event_count"] <= n < (new_first or boundary):
                raise Incomplete("a notification was lost outside the selected reset outage")
    requested = {}
    previous_tx, previous_accept = 0, 0
    for n, event in enumerate(events):
        if event.get("state") == "notification_requested":
            ident = event.get("globalTxSequence")
            if type(ident) is not int or ident <= 0 or ident in requested:
                raise Incomplete("reset source notification request identity is invalid or repeated")
            requested[ident] = (n, event)
        elif event.get("state") == "notification_accepted":
            ident, when = event.get("globalTxSequence"), event.get("hostMonotonicNs")
            source = requested.get(ident)
            if (type(ident) is not int or ident <= previous_tx or type(when) is not int
                    or when < previous_accept or source is None or source[0] >= n
                    or n >= boundary or when < source[1].get("hostMonotonicNs", 0)
                    or any(event.get(k) != source[1].get(k) for k in
                           ("payloadHex", "characteristic", "stimulusSequence", "emissionOrdinal"))):
                raise Incomplete("reset source accepted notification does not rejoin its ordered actual request")
            if outage and outage[0][0] < n <= (outage[1][0] if len(outage) == 2 else boundary):
                raise Incomplete("source accepted a notification inside the observed inactive transport")
            if outage and len(outage) == 2 and n > outage[1][0] and source[0] <= outage[1][0]:
                raise BehaviorFailure("a pre-rejoin queued notification survived the reset/rejoin")
            previous_tx, previous_accept = ident, when
    if final and (not outage or len(outage) != 2 or new_first is None):
        raise Incomplete("the selected reset never completed one fresh upstream rejoin")
    return {"original_generation": old, "new_generation": current,
            "outage_event_indices": [n for n, _ in outage or []], "new_callback_index": new_first,
            "callbacks": previous_seq, "native_stop_index": boundary if final else None,
            "full_model_original": True, "non_target_rejections": non_target}


def usb_boot(rows, reset, before, after):
    """Reparse original LoggedLink chunks; never drain or replace the serial owner."""
    if not j._bounds([reset.get("request_before_ns"), reset.get("request_after_ns")]):
        raise Incomplete("USB reset has no actual input bounds")
    if (after.get("mode") != "normal" or after.get("boot") == before.get("boot")
            or any(after.get(k) != before.get(k) for k in ("git", "image", "slot", "persist", "enabled"))):
        raise BehaviorFailure("reset status lost identity, selected settings or a fresh normal boot")
    previous, raw = 0, bytearray()
    for row in rows:
        when = row.get("host_monotonic_ns")
        if type(when) is not int or when < previous or when < reset["request_before_ns"]:
            raise Incomplete("USB boot chunk clock is not a post-reset monotonic observation")
        previous = when
        try:
            raw.extend(bytes.fromhex(row["bytes_hex"]))
        except (KeyError, TypeError, ValueError):
            raise Incomplete("USB reset chunk is malformed") from None
    lines = bytes(raw).decode("utf-8", errors="replace").replace("\r", "\n").splitlines()
    if any(re.search(r"Guru Meditation|panic(?:ked|'ed)|assert(?:ion)? failed|abort\(\)|stack canary|Brownout", line, re.I) for line in lines):
        raise BehaviorFailure("USB reset observed a panic, assertion or brownout")
    boots = [(n, parse_runtime_boot_identity(line)) for n, line in enumerate(lines) if line.startswith("BOOT ")]
    reasons = [n for n, line in enumerate(lines) if line.startswith("rst:")]
    ready = [n for n, line in enumerate(lines) if re.fullmatch(r"\[Boot\] Ready gate opened at [0-9]+ ms(?: \(timeout\))?", line)]
    setup = [n for n, line in enumerate(lines) if re.fullmatch(r"\[Boot\] setup total: [0-9]+ ms", line)]
    rom = re.fullmatch(r"rst:0x15 \(USB_UART_CHIP_RESET\),boot:0x([0-9a-f]+) \(SPI_FAST_FLASH_BOOT\)",
                       lines[reasons[0]]) if len(reasons) == 1 else None
    # The ROM reports GPIO_STRAP as a number, not a stable boot-mode enum.
    # GPIO_STRAPPING is 16 bits; the native mode description identifies normal
    # SPI flash boot. Preserve the observed strap value without interpreting
    # different board strap samples as a changed reset mechanism.
    strap = int(rom[1], 16) if rom is not None else None
    if (len(boots) != 1 or len(reasons) != 1 or len(ready) != 1 or len(setup) != 1
            or rom is None or not 0 <= strap <= 0xffff or rom[1] != f"{strap:x}"
            or not reasons[0] < boots[0][0] < ready[0] < setup[0]
            or not re.search(r"(?:^| )reset=USB(?: |$)", lines[boots[0][0]])):
        raise Incomplete("USB reset lacks one exact native-reset BOOT→ready→setup sequence")
    identity = boots[0][1]
    if identity != {"boot_id": after["boot"], "git_sha": after["git"], "image_id": after["image"]}:
        raise Incomplete("USB BOOT does not match the new independently queried runtime identity")
    banners = [(n, line) for n, line in enumerate(lines) if line.startswith("ESP-ROM:")]
    if len(banners) > 1 or any(n >= reasons[0] or not re.fullmatch(r"ESP-ROM:esp32s3-[0-9]{8}", line) for n, line in banners):
        raise Incomplete("USB reset observed repeated or malformed ROM startup")
    return {"check": BOOT, "result": "PASS", "before": before, "after": after,
            "boot_identity": identity, "chunks": len(rows), "bytes": len(raw),
            "rom_boot": {"reset_reason": 0x15, "reset_reason_name": "USB_UART_CHIP_RESET",
                         "strap_value": strap, "strap_hex": f"0x{strap:x}", "mode": "SPI_FAST_FLASH_BOOT"},
            "scope": "one selected USB reset and observed normal-runtime readiness; no power-loss equivalence"}


class ResetOwner(app.Interruption):
    def __init__(self, runner, driver, proof, original):
        self.runner, self.driver, self.device, self.proof = runner, driver, driver.device, proof
        self.original = deepcopy(original)
        self.path = Path(runner.directory) / OWNER
        if self.path.exists():
            raise Incomplete("reset ownership already exists; no fault input is repeated")
        self.data = {"schema": 1, "identity": j._identity(runner.expected),
            "session_id": driver.session_id, "boot_id": driver.boot_id,
            "serial": runner.args.android_serial, "adb": runner.args.adb,
            "observer_apk_sha256": runner.args.android_observer_apk_sha256,
            "original_model": deepcopy(original), "original_pid": proof["original_process"]["pid"],
            "process_reads": [], "inputs": [], "restoration": "required", "source_started": False, "collection_completed": False}
        self.save()

    def save(self):
        atomic_json(self.path, self.data)
        atomic_json(Path(self.runner.directory) / PROOF, self.proof)

    def source(self):
        j._pump(self.runner)
        return source_history(self.runner.replay.events, self.original, self.data.get("reset"))

    def reset_once(self, before, *, reset_factory=native_usb_reset_strategy, seconds=75):
        if "reset" in self.data:
            raise Incomplete("one reset has already been attempted; no repeated RTS pulse")
        self.source()
        reset, metadata = reset_factory(self.runner.link.serial)
        log = Path(self.runner.link.log.name)
        record = {"attempts": 1, "before_event_count": len(self.runner.replay.events),
            "request_before_ns": time.monotonic_ns(), "transport_outcome": "uncertain",
            "usb_log": log.name, "usb_start_offset": log.stat().st_size, "strategy": metadata,
            "error_release_policy": "one RTS-low release of this same owned handle; never another high pulse"}
        self.data["reset"] = record
        self.save()
        cancelled = None
        journal_error = None
        try:
            reset()
            record["transport_outcome"] = "control_sequence_completed"
        except BaseException as exc:
            record["error"] = type(exc).__name__ + ": " + str(exc)
            if not isinstance(exc, Exception):
                cancelled = exc
            # This is a low-only compensation, never another reset pulse. A
            # partial control-line failure must not leave RTS asserted forever.
            record["release_only"] = {"attempts": 1, "before_ns": time.monotonic_ns(), "outcome": "uncertain"}
            try:
                self.save()
            except BaseException as write_error:
                # The initial intent already owns this low-only error return.
                # Disk failure cannot keep the electrical reset line asserted.
                journal_error = write_error
                record["release_only"]["journal_error"] = type(write_error).__name__ + ": " + str(write_error)
                if cancelled is None and not isinstance(write_error, Exception):
                    cancelled = write_error
            try:
                self.runner.link.serial.setRTS(False)
                record["release_only"]["outcome"] = "released"
            except BaseException as release_error:
                record["release_only"]["error"] = type(release_error).__name__ + ": " + str(release_error)
                if cancelled is None and not isinstance(release_error, Exception):
                    cancelled = release_error
            finally:
                record["release_only"]["after_ns"] = time.monotonic_ns()
        finally:
            record["request_after_ns"] = time.monotonic_ns()
            try:
                self.save()
            except BaseException as write_error:
                journal_error = journal_error or write_error
                if cancelled is None and not isinstance(write_error, Exception):
                    cancelled = write_error
        if cancelled is not None:
            raise cancelled
        if journal_error is not None:
            raise Incomplete("reset result journal could not be preserved after the one owned input: " + str(journal_error)) from journal_error
        # USB Client already reopens a lost handle using the saved physical USB
        # identity. Only read-only status is polled; the RTS sequence is never repeated.
        deadline = time.monotonic() + seconds
        last = None
        while time.monotonic() < deadline:
            try:
                after = self.runner.device.status(timeout=min(2, deadline-time.monotonic()), attempts=1, deadline=deadline)
                if after["mode"] == "normal" and after["boot"] != before["boot"]:
                    self.runner.link.log.flush()
                    raw = log.read_bytes()[record["usb_start_offset"]:]
                    observed = usb_boot([json.loads(line) for line in raw.splitlines()], record, before, after)
                    record.update(state="fresh_boot_verified", after=after)
                    self.proof["boot"] = observed
                    self.save()
                    return after
            except (OSError, Incomplete, TransportError) as exc:
                last = exc
            # Source/camera capture continue in their existing processes even
            # while USB re-enumerates. Poll their actual liveness without another serial owner.
            self.runner.replay.poll()
            for capture in (self.runner.replay, self.runner.camera):
                problem = capture.health_problem() if capture is not None else None
                if problem:
                    raise Incomplete("capture failed during DUT reset: " + problem)
            time.sleep(.05)
        raise Incomplete("one selected USB reset did not establish fresh boot/readiness: " + str(last))

    def wait_rejoin(self, *, seconds=75):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            graph = self.source()
            start = graph["new_callback_index"]
            if start is not None:
                phase = j.accepted_phase(self.runner.replay.events[start:], 1)
                hidden = [e for e in self.runner.replay.events[start:] if e.get("state") == "advertising_state"]
                # The advertiser can become hidden before the first query. Use
                # the actual last sampled property, never desired configuration.
                if not hidden:
                    hidden = [e for e in self.runner.replay.events if e.get("state") == "advertising_state"]
                state = hidden[-1] if hidden else {}
                if phase and state.get("advertising") is False and state.get("hiddenAfterSubscribe") is True and state.get("displaySubscribed") is True:
                    self.proof["rejoined_original_warning"] = phase
                    self.proof["rejoin"] = graph
                    self.save()
                    return phase
            self.runner.wait(.05)
        raise Incomplete("new DUT boot did not rejoin the same original-model source and live warning")

    def retire_client(self):
        row = {"label": "before_live_stop", **self.device.process_state(app.PACKAGE)}
        self.data["process_reads"].append(row)
        self.save()
        if app.running(row, self.driver.boot_id) and row["pid"] == self.data["original_pid"]:
            self.lifecycle_once("stop_live")
        elif not app.stopped(row, self.driver.boot_id):
            raise Incomplete("post-reset app process is neither original owned PID nor positively absent")
        absent = self.process("after_live_stop", absent=True)
        self.data["stop_verified"] = True
        self.proof["stopped_warning_start_ns"] = absent["host_end_ns"]
        self.runner.wait(1.2)
        end = self.process("after_stopped_warning", absent=True)
        self.proof["stopped_warning_end_ns"] = end["host_start_ns"]
        self.save()


def read_usb_range(directory, selection):
    name = selection.get("path")
    if not isinstance(name, str) or Path(name).name != name:
        raise Incomplete("USB proof path is not a retained log basename")
    path = Path(directory) / name
    start, end = selection.get("start"), selection.get("end")
    if path.is_symlink() or type(start) is not int or type(end) is not int or not 0 <= start < end <= path.stat().st_size:
        raise Incomplete("USB proof range is absent or invalid")
    raw = path.read_bytes()[start:end]
    if hashlib.sha256(raw).hexdigest() != selection.get("sha256"):
        raise Incomplete("original selected USB reset bytes changed")
    return [json.loads(line) for line in raw.splitlines()]


def _window(runner):
    start = time.monotonic_ns()
    runner.wait(1.2)
    return [start, time.monotonic_ns()]


def _before_reset(runner, driver, *, evidence_only):
    connect = driver.semantic_click("initial_connect", j._selector("btConnect", text="Connect", clickable=True))
    connection_state = j._connection_state(evidence_only)
    j._wait_navigation(runner, driver, connect, connection_state, label="initial_connected", seconds=60)
    phase = j._wait_phase(runner, 1, advance=True)
    # The accepted source bundle establishes the live input. Confirm the phone is still attached.
    required = connection_state if evidence_only else {
        "connected": True, "has_alert": True, "band": "ka", "frequency": "34.700", "counter": "1"}
    observation = j._wait_app(runner, driver, required, start_ns=phase["accepted_ns"], label="before_dut_reset")
    window = _window(runner)
    if evidence_only:
        settled = j._wait_app(runner, driver, connection_state, start_ns=window[1], label="settled_before_dut_reset")
        observation = {**observation, "result": "CAPTURED", "settled_witness": settled["witness"]}
    return observation, window


def _reset_settings(journal, snapshot, boot, address, *, verify_return=False):
    """Compare the untouched post-reset snapshot, accounting for one newly learned peer."""
    baseline = journal.value["baseline"]["devices"]
    target = journal.value.get("replay_target", {})
    row = dict(address=address, name="", defaultProfile=0, connected=False)
    validate_snapshot(snapshot)
    catalog = snapshot["devices"]
    if (address is None or target.get("address") != address or target.get("captured_boot") != boot
            or any(device["address"] == address for device in baseline["devices"])
            or catalog["count"] != baseline["count"] + 1 or catalog["devices"].count(row) != 1):
        if verify_return:
            raise Incomplete("Recorded temporary detector does not match the reset capture")
        return (*journal.restoration_differences(snapshot), {})

    capture_path = journal.path.parent / f"replay-target-{boot}.json"
    if capture_path.is_symlink() or not capture_path.is_file():
        raise Incomplete("Missing reset replay target")
    capture = json.loads(capture_path.read_bytes())
    source = capture.get("provenance", {})
    if (capture.get("address") != address or capture.get("available") is not True
            or source.get("captureTimedOut") is not False
            or not j._same(source.get("capturedBootId"), boot)
            or not j._same(source.get("sessionGeneration"), target["session_generation"])):
        raise Incomplete("Temporary detector lacks the admitted post-reset session")

    comparable = deepcopy(snapshot)
    comparable["devices"]["devices"].remove(row)
    comparable["devices"]["count"] -= 1
    if verify_return:
        path = journal.path.parent / "temporary-detector.json"
        if path.is_symlink() or not path.is_file():
            raise Incomplete("Missing temporary detector return")
        receipt = json.loads(path.read_bytes())
        if (journal.value["restoration"] != "verified" or differences(receipt.get("target"), target)
                or differences(receipt.get("row"), row) or receipt.get("capture_sha256") != sha(capture_path)
                or type(receipt.get("intent_ns")) is not int or type(receipt.get("observed_ns")) is not int
                or not 0 < receipt["intent_ns"] < receipt["observed_ns"]
                or differences(semantic_snapshot(receipt.get("before")), semantic_snapshot(snapshot))
                or differences(semantic_snapshot(receipt.get("after")), semantic_snapshot(comparable))):
            raise Incomplete("Temporary detector return differs from the reset capture")
    return (*journal.restoration_differences(comparable), {"temporary_replay_address": address})


def _run_reset(runner, original):
    evidence_only = getattr(runner.args, "evidence_only", False)
    directory, driver, proof, timeout = app.prepare(runner, original, startup_file=STARTUP)
    runner.plan.pop("live_interruption", None)
    runner.plan["dut_reset"] = {"proof_file": PROOF}
    proof.update(scope="one owned live DUT USB reset, same source model, one explicit app reconnect",
        physical_scope="settled all-exposure warning before and after reset; no uninterrupted warning or reset-latency claim")
    owner, error = None, None
    try:
        audio, display, slots = (runner.http.request("/api/audio/settings"), runner.http.display(),
                                  runner.http.request("/api/autopush/slots"))
        if any(audio.get(k) is not False for k in ("alertVolumeFadeEnabled", "speedMuteEnabled", "stealthEnabled")):
            raise Incomplete("reset case requires existing quiet policies off, without preference changes")
        proof["fixture_before"] = {"audio": audio, "display": display, "slots": slots, "screen_timeout_ms": timeout}
        normal = runner.mode("normal")
        proof["normal_before"] = normal
        if getattr(runner.args, "shared_session", None) is not None:
            runner.admit_idle_camera(normal)
        runner.replay = ReplaySession(Path(runner.args.replay_executable), directory / "replay", "jbv1",
            authored=jbv1_scenario(live_seconds=600))
        atomic_json(runner.replay.out_dir / "detector-state.json", original)
        owner = ResetOwner(runner, driver, proof, original)
        owner.data["source_started"] = True
        owner.save()
        runner.replay.start()
        proof["initial_idle"] = runner.replay.release_after_idle(3, pump=runner.pump)
        j._wait_phase(runner, 0)
        hidden = [e for e in runner.replay.events if e.get("state") == "advertising_state"][-1]
        if not (hidden.get("hiddenAfterSubscribe") is True and hidden.get("advertising") is False
                and hidden.get("hideAfterSubscribeConfigured") is True and hidden.get("displaySubscribed") is True):
            raise Incomplete("upstream fixture was not actually hidden before app connection")
        owner.source()
        proof["original_warning"], proof["before_reset_window"] = _before_reset(
            runner, driver, evidence_only=evidence_only)
        owner.reset_once(normal)
        owner.wait_rejoin()
        # The app can either retain its original process or auto-quit after the
        # link loss. Only those two observed states authorize a fresh Main.
        owner.retire_client()
        owner.advance_stopped(2)
        phase = owner.advance_stopped(3)
        owner.reconnect(phase)
        proof["after_reset_window"] = _window(runner)
        for index in (4, 5, 6):
            phase = j._wait_phase(runner, index, advance=True)
            expected = {"connected": True, "has_alert": index == 5}
            if index == 5:
                expected.update(band="ka", frequency="34.700", counter="1")
            j._observe_passive_phase(runner, driver, expected, start_ns=phase["accepted_ns"], label="tail_" + str(index))
            owner.source()
        after = runner.status()
        if any(after[k] != owner.data["reset"]["after"][k] for k in ("git", "image", "mode", "boot", "slot", "persist", "enabled")):
            raise BehaviorFailure("a second DUT boot or runtime setting change occurred after the selected reset")
        proof["normal_after"] = after
        proof["collection_completed"] = True
    except BaseException as exc:
        error = exc
        proof["collection_error"] = type(exc).__name__ + ": " + str(exc)
    finally:
        if runner.replay is not None:
            replay = runner.replay
            try:
                result = replay.finish(proof["collection_completed"])
                if result.get("graceful_stop_confirmed") is True:
                    runner.replay = None
                proof["source_artifacts"] = {name: sha(replay.out_dir / name) for name in
                    ("v1replay.log", "behavior_replay_result.json", "detector-state.json", "replay_scenario.json", "launch-intent.json")}
                # Preservation and fault qualification are independent: even a
                # failed reset must retain the unchanged final detector model.
                if (result.get("graceful_stop_confirmed") is not True
                        or not j._same(json.loads((replay.out_dir / "detector-state.json").read_bytes()), original)
                        or any(not j._same(e.get("modelState"), original) for e in replay.events if e.get("state") == "detector_command")):
                    raise Incomplete("reset source shutdown or original full model remains unverified")
                if owner is not None:
                    owner.data["restoration"] = "verified"
                    owner.save()
                if proof["collection_completed"]:
                    proof["source_history"] = source_history(replay.events, original, owner.data["reset"], final=True)
                    if result.get("lifecycle_completed") is not True:
                        raise Incomplete("all seven source phases did not complete")
            except BaseException as exc:
                error = error or exc
                proof["collection_completed"] = False
                proof["source_finish_error"] = type(exc).__name__ + ": " + str(exc)
        if owner is not None and owner.data.get("reset"):
            record = owner.data["reset"]
            log = Path(runner.directory) / record["usb_log"]
            runner.link.log.flush()
            raw = log.read_bytes()[record["usb_start_offset"]:]
            proof["usb_range"] = {"path": log.name, "start": record["usb_start_offset"],
                "end": log.stat().st_size, "sha256": hashlib.sha256(raw).hexdigest()}
        proof.update(android_observations=driver.observations, android_actions=driver.actions,
                     android_observation_errors=driver.observation_errors)
        if owner is not None:
            owner.data["collection_completed"] = proof["collection_completed"]
            owner.save()
        atomic_json(Path(runner.directory) / PROOF, proof)
    if error is not None:
        raise error
    if not proof["collection_completed"]:
        raise Incomplete("reset collection remains incomplete")
    # Read the actual post-fault persistent state BEFORE normal Runner recovery
    # is allowed to compensate anything. This adds no settings/profile write.
    runner.observe_replay_target()
    after = runner.http.snapshot()
    raw, profiles = runner.device.backup()
    (directory / "post-reset-usb.json").write_bytes(raw)
    peer = getattr(runner.args, "replay_peer", None)
    differences, metadata, temporary = _reset_settings(
        runner.journal, after, proof["normal_after"]["boot"], peer.address if peer is not None else None)
    differences.extend(runner.journal.usb_differences(raw, profiles))
    atomic_json(directory / "post-reset-settings.json", {"snapshot": after, "profiles": profiles,
        "raw_profiles_sha256": hashlib.sha256(raw).hexdigest(), "differences": differences, "runtime_metadata": metadata,
        **temporary})
    if differences:
        raise BehaviorFailure("DUT reset changed persistent settings/profiles before recovery: " + ", ".join(differences[:12]))
    proof["fixture_after"] = {"audio": runner.http.request("/api/audio/settings"), "display": runner.http.display(),
        "slots": runner.http.request("/api/autopush/slots"), "screen_timeout_ms": driver.device.screen_timeout_ms()}
    if not j._same(proof["fixture_before"], proof["fixture_after"]):
        raise BehaviorFailure("DUT reset changed a fixture preference")
    proof["post_settings_sha256"] = sha(directory / "post-reset-settings.json")
    proof["checks"] = collection_checks(evidence_only=evidence_only)
    atomic_json(Path(runner.directory) / PROOF, proof)
    runner.checks.extend(proof["checks"])
    return []


def causal_joins(proof, owner, events, controls):
    reset = owner.get("reset", {})
    if reset.get("state") != "fresh_boot_verified" or type(reset.get("attempts")) is not int or reset["attempts"] != 1:
        raise Incomplete("reset has no single owned fresh-boot disposition")
    records, actions = proof.get("android_observations", []), proof.get("android_actions", [])
    if [a.get("kind") for a in actions] != ["initial_connect", "reconnect_after_live_stop"]:
        raise Incomplete("reset requires exactly the initial and one fresh app Connect")
    j._require_pass(j.grade_state(records, {"connected": True, "has_alert": True, "band": "ka", "frequency": "34.700", "counter": "1"},
        session_id=owner["session_id"], boot_id=owner["boot_id"], package=app.PACKAGE,
        start_ns=j.accepted_phase(events, 1)["accepted_ns"], deadline_ns=reset["request_before_ns"]))
    for action in actions:
        receipt = action.get("control_receipt") or {}
        source = [r for r in records if r.get("source_id") == action.get("source_id")]
        if (action.get("input_method") != "semantic_click" or receipt.get("control_action") != "click"
                or any(receipt.get(k) is not True for k in ("response_admitted", "action_attempted", "accepted"))
                or receipt.get("target_resource_id") != app.PACKAGE+":id/btConnect"
                or action.get("target", {}).get("resource_id") != app.PACKAGE+":id/btConnect"
                or action.get("target", {}).get("text") != "Connect"
                or len(source) != 1 or source[0].get("fields") != {"connected": False, "screen": "main"}
                or source[0]["ui_xml_sha256"] != action.get("raw_source", {}).get("sha256")
                or source[0]["host_bounds_ns"][1] > action["host_bounds_ns"][0]
                or action.get("session_id") != owner["session_id"] or action.get("boot_id") != owner["boot_id"]
                or receipt.get("observer_apk_sha256") != owner["observer_apk_sha256"]):
            raise Incomplete("reset Connect does not bind its fresh raw Main and actual native receipt")
    graph = source_history(events, owner["original_model"], reset, final=True)
    new = graph["new_callback_index"]
    rejoined = j.accepted_phase(events[new:], 1)
    if not rejoined or not j._same(rejoined, proof.get("rejoined_original_warning")):
        raise Incomplete("reset lacks its exact fresh-epoch accepted original warning")
    phases = {i: j.accepted_phase(events, i) for i in range(7)}
    if len(controls) != 6 or any(value is None for value in phases.values()):
        raise Incomplete("reset does not retain every one of the seven source phases")
    for i, control in enumerate(controls, 1):
        phase = phases[i]
        if (control.get("control_sequence") != i or control.get("expected_phase") != "external_"+str(i)
                or not j._bounds([control.get("request_before_ns"), control.get("request_after_ns")])
                or not phases[i-1]["accepted_ns"] <= control["request_before_ns"] <= phase["request"]["requestedHostMonotonicNs"] <= phase["accepted_ns"]):
            raise Incomplete("reset phase does not join its original one-shot source control")
    process = owner.get("process_reads", [])
    if [r.get("label") for r in process] != list(app.PROCESS_STAGES):
        raise Incomplete("reset app lifecycle lacks all bounded process reads")
    named = {r["label"]: r for r in process}
    for i, row in enumerate(process):
        if row.get("package") != app.PACKAGE or not j._bounds([row.get("host_start_ns"), row.get("host_end_ns")]):
            raise Incomplete("reset app process has no canonical package/time bounds")
        if i and row["host_start_ns"] < process[i-1]["host_end_ns"]:
            raise Incomplete("reset process observations overlap or reverse")
        if row["label"] == "before_live_stop":
            valid = app.stopped(row, owner["boot_id"]) or app.running(row, owner["boot_id"]) and row["pid"] == owner["original_pid"]
        elif row["label"] in ("after_owned_relaunch", "after_fresh_warning"):
            valid = app.running(row, owner["boot_id"], different_from=owner["original_pid"]) and row["pid"] == owner.get("new_pid")
        else:
            valid = app.stopped(row, owner["boot_id"])
        if not valid:
            raise Incomplete("reset process is neither owned nor positively stopped at its declared boundary")
    if rejoined["accepted_ns"] > named["before_live_stop"]["host_start_ns"]:
        raise Incomplete("reset retired the app before the new upstream warning was delivered")
    inputs = owner.get("inputs", [])
    wanted = (["stop_live"] if app.running(named["before_live_stop"], owner["boot_id"]) else []) + ["launch_after_new_warning"]
    if [r.get("kind") for r in inputs] != wanted:
        raise Incomplete("reset app stop/launch attempts differ from the observed ownership route")
    for row in inputs:
        if row.get("attempts") != 1 or type(row.get("attempts")) is not int or not j._bounds([row.get("request_before_ns"), row.get("request_after_ns")]):
            raise Incomplete("reset app lifecycle input is repeated or unclocked")
    if wanted[0] == "stop_live" and not (named["before_live_stop"]["host_end_ns"] <= inputs[0]["request_before_ns"] <= inputs[0]["request_after_ns"] <= named["after_live_stop"]["host_start_ns"]):
        raise Incomplete("owned app stop does not join its prior running and subsequent absent PID reads")
    for row, index in zip(proof.get("stopped_phases", []), (2, 3)):
        before, after, control = named["before_stopped_phase_"+str(index)], named["after_stopped_phase_"+str(index)], controls[index-1]
        phase = phases[index]
        if not j._same(row, {"index": index, "before": before, "phase": {**phase, "control": control}, "after": after}):
            raise Incomplete(f"reset phase {index} differs from its recorded process reads or source control")
        # The replay may process the byte before the writer timestamps its return.
        # Bound both timelines by the same stopped-process reads.
        start, end = before["host_end_ns"], after["host_start_ns"]
        if not start <= control["request_before_ns"] <= control["request_after_ns"] <= end:
            raise Incomplete(f"reset phase {index} control write outside stopped-process reads")
        if not control["request_before_ns"] <= phase["request"]["requestedHostMonotonicNs"] <= phase["accepted_ns"] <= end:
            raise Incomplete(f"reset phase {index} delivery outside stopped-process reads")
    if [r.get("index") for r in proof.get("stopped_phases", [])] != [2, 3]:
        raise Incomplete("reset lacks both actual source advances while the app was stopped")
    launch = inputs[-1]
    main = owner.get("relaunch_main")
    if (not phases[3]["accepted_ns"] <= named["before_owned_relaunch"]["host_start_ns"] <= named["before_owned_relaunch"]["host_end_ns"] <= launch["request_before_ns"] <= launch["request_after_ns"] <= named["after_owned_relaunch"]["host_start_ns"]
            or main not in records or main.get("fields") != {"connected": False, "screen": "main"}
            or not named["after_owned_relaunch"]["host_end_ns"] <= main["host_bounds_ns"][0] <= main["host_bounds_ns"][1] <= actions[-1]["host_bounds_ns"][0]):
        raise Incomplete("reset relaunch/Main/Connect were not a fresh causal chain")
    returned = j.grade_state(records, {"connected": True, "has_alert": True, "band": "ka", "frequency": "34.850", "counter": "1"},
        session_id=owner["session_id"], boot_id=owner["boot_id"], package=app.PACKAGE,
        start_ns=max(phases[3]["accepted_ns"], actions[-1]["host_bounds_ns"][1]),
        deadline_ns=min(proof.get("qualification_closed_ns", 0), actions[-1]["host_bounds_ns"][1]+60_000_000_000))
    j._require_pass(returned)
    if (not j._same(returned.get("witness"), proof.get("fresh_warning", {}).get("witness"))
            or not returned["witness"]["host_bounds_ns"][1] <= named["after_fresh_warning"]["host_start_ns"] <= named["after_fresh_warning"]["host_end_ns"] <= proof["qualification_closed_ns"]):
        raise Incomplete("reset fresh UI does not join the new process and original collection boundary")
    app.reject_stale(records, actions[-1], phases[3], proof["qualification_closed_ns"])
    return phases


def analyze_reset(directory, *, frames_factory=RecordedFrames):
    directory = Path(directory)
    proof, owner, plan = (json.loads((directory/name).read_bytes()) for name in
                          (PROOF, OWNER, "observations.json"))
    if (proof.get("collection_completed") is not True or owner.get("collection_completed") is not True
            or owner.get("restoration") != "verified" or plan.get("capture_completed") is not True
            or not j._same(proof.get("identity"), plan.get("identity"))
            or not j._same(owner.get("identity"), plan.get("identity"))
            or not j._same(proof.get("fixture_before"), proof.get("fixture_after"))):
        raise Incomplete("reset needs its complete identity-bound source/model/settings and camera collection")
    from jbv1_fixture import admit_model_copy
    admit_model_copy(directory, "jbv1-dut-reset", owner["original_model"], loader=load_reset_model)
    replay_dir = directory / "jbv1/replay"
    required = {"v1replay.log", "behavior_replay_result.json", "detector-state.json", "replay_scenario.json", "launch-intent.json"}
    if set(proof.get("source_artifacts", {})) != required:
        raise Incomplete("reset lacks every immutable native source artifact")
    for name, digest in proof["source_artifacts"].items():
        if (replay_dir/name).is_symlink() or sha(replay_dir/name) != digest:
            raise Incomplete("reset source artifact changed")
    replay = json.loads((replay_dir / "behavior_replay_result.json").read_bytes())
    events = replay["events"]
    raw = [json.loads(line.split("V1REPLAY_EVENT ", 1)[1]) for line in (replay_dir/"v1replay.log").read_text().splitlines() if "V1REPLAY_EVENT " in line]
    if not j._same(raw, [{k: v for k, v in e.items() if k != "observerHostMonotonicNs"} for e in events]):
        raise Incomplete("reset source result omitted or changed a native log event")
    source_history(events, owner["original_model"], owner["reset"], final=True)
    if (replay.get("lifecycle_completed") is not True or replay.get("graceful_stop_confirmed") is not True
            or not j._same(json.loads((replay_dir/"detector-state.json").read_bytes()), owner["original_model"])):
        raise Incomplete("reset source lifecycle/disk original state is unverified")
    for row in proof["android_observations"]:
        name = row["ui_xml_path"]
        path = directory / "jbv1/android" / name
        if Path(name).name != name or path.is_symlink() or sha(path) != row["ui_xml_sha256"]:
            raise Incomplete("reset app XML changed")
        from types import SimpleNamespace
        ui = SimpleNamespace(nodes=parse_ui(path.read_text()), foreground_activity=row["foreground_activity"])
        if not j._same(j.read_v1_fields(ui), row["fields"]):
            raise Incomplete("reset app projection differs from its raw actual XML")
    phases = causal_joins(proof, owner, events, replay.get("control_requests", []))
    boot = usb_boot(read_usb_range(directory, proof["usb_range"]), owner["reset"], proof["normal_before"], proof["normal_after"])
    journal = RecoveryJournal.load(directory)
    settings_path = directory / "jbv1/post-reset-settings.json"
    if sha(settings_path) != proof.get("post_settings_sha256"):
        raise Incomplete("reset post-fault settings artifact changed")
    settings = json.loads(settings_path.read_bytes())
    raw_settings = (directory / "jbv1/post-reset-usb.json").read_bytes()
    differences, _, _ = _reset_settings(journal, settings["snapshot"], proof["normal_after"]["boot"],
        settings.get("temporary_replay_address"), verify_return="temporary_replay_address" in settings)
    differences.extend(journal.usb_differences(raw_settings, settings["profiles"]))
    if differences or settings.get("differences") != [] or hashlib.sha256(raw_settings).hexdigest() != settings.get("raw_profiles_sha256"):
        raise BehaviorFailure("reset independently retained settings/profiles differ from the original baseline")
    windows = [proof.get("before_reset_window"), [proof.get("stopped_warning_start_ns"), proof.get("stopped_warning_end_ns")], proof.get("after_reset_window")]
    if (not all(j._bounds(window) and 1_000_000_000 <= window[1]-window[0] <= 2_000_000_000 for window in windows)
            or windows[0][0] < proof["original_warning"]["witness"]["host_bounds_ns"][1]
            or windows[0][1] > owner["reset"]["request_before_ns"]
            or windows[1][0] != owner["process_reads"][1]["host_end_ns"]
            or windows[1][1] != owner["process_reads"][2]["host_start_ns"]
            or windows[1][1] > phases[2]["request"]["requestedHostMonotonicNs"]
            or windows[2][0] < proof["fresh_warning"]["witness"]["host_bounds_ns"][1]
            or windows[2][1] > phases[4]["request"]["requestedHostMonotonicNs"]):
        raise Incomplete("reset physical windows are not closed causal warning intervals")
    physical = []
    frames = frames_factory(directory / "camera")
    physical_scopes = (
        "every retained camera exposure in the closed settled original-warning window before the owned DUT reset",
        "every retained camera exposure between stopped-process boundary reads after the source rejoined",
        "every retained camera exposure in the closed settled fresh-warning window after the owned app reconnect",
    )
    for index, (window, phase) in enumerate(zip(windows, (phases[1], proof["rejoined_original_warning"], phases[3]))):
        rows = frames.native_observations(*window, j.observe_jbv1_primary)
        report = app.grade_physical(rows, *window, phase["expected"])
        report["scope"] = physical_scopes[index]
        physical.append(report)
        atomic_json(directory / f"jbv1/reset-physical-{index}.json", {"window_ns": window, "observations": rows, "result": report})
    result = "FAIL" if any(r["result"] == "FAIL" for r in physical) else "PASS" if all(r["result"] == "PASS" for r in physical) else "INCOMPLETE"
    atomic_json(directory / "jbv1/reset-independent-audit.json", {"boot": boot,
        "source": source_history(events, owner["original_model"], owner["reset"], final=True),
        "settings_differences": differences, "fresh_warning": proof["fresh_warning"], "physical_result": result})
    # The collector owns four named checks and shared cleanup owns Android
    # restoration. Revalidation may fail this analysis, but must not duplicate
    # those names when Runner appends this independent physical result.
    return physical_check(result, physical)


def load_reset_model(value, *, expected_sha256=None):
    from jbv1_fixture import load_standard_model
    return load_standard_model(value, expected_sha256=expected_sha256)


def run_reset(runner):
    from jbv1_fixture import copy_model
    fixture = copy_model(runner, "jbv1-dut-reset", loader=load_reset_model)
    return _run_reset(runner, fixture["model"])


def assert_restored(runner):
    """Refuse app stop while this source or latest client process is uncertain."""
    path = Path(runner.directory) / OWNER
    startup_path = Path(runner.directory) / STARTUP
    if not path.exists() and not startup_path.exists():
        return "not_needed"
    startup = json.loads(startup_path.read_bytes()) if startup_path.exists() else {}
    if startup.get("state") != "Main_and_process_verified":
        raise Incomplete("reset startup has no verified Main/process owner before app stop")
    owner = json.loads(path.read_bytes()) if path.exists() else None
    binding = owner if owner is not None else startup
    expected_pid = startup.get("pid")
    if owner is not None:
        from jbv1_fixture import admit_model_copy
        admit_model_copy(runner.directory, "jbv1-dut-reset", owner["original_model"], loader=load_reset_model)
        if owner.get("source_started") is not False and (owner.get("source_started") is not True
                or owner.get("restoration") != "verified" or runner.replay is not None):
            raise Incomplete("reset source or full original model remains unverified before app stop")
        stopped_inputs = [row for row in owner.get("inputs", []) if row.get("kind") == "stop_live"]
        launches = [row for row in owner.get("inputs", []) if row.get("kind") == "launch_after_new_warning"]
        if stopped_inputs and owner.get("stop_verified") is not True:
            raise Incomplete("reset client stop has no positive absence; refusing a repeat stop")
        expected_pid = owner.get("new_pid") if launches else owner.get("original_pid")
    if type(expected_pid) is not int or binding.get("identity") != j._identity(runner.expected):
        raise Incomplete("reset current app process has no bound owner")
    device = AndroidDevice.select(binding["serial"], adb=binding["adb"], observation_backend="observer",
        observer_apk_sha256=binding["observer_apk_sha256"])
    actual = device.process_state(app.PACKAGE)
    if not (app.stopped(actual, binding["boot_id"])
            or app.running(actual, binding["boot_id"]) and actual["pid"] == expected_pid):
        raise Incomplete("reset current process is outside its latest owned launch")
    return "verified"
