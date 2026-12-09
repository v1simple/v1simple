"""Six-slot sweep programming through the existing preserving behavior Runner."""

from copy import deepcopy
import hashlib
import json
from pathlib import Path
import time

from android import AndroidDevice
from behavior_capture import jbv1_programming_scenario
from behavior_state import BehaviorFailure, Incomplete, atomic_json
from jbv1 import (
    SELECTED_APP_BUILD,
    Jbv1Driver,
    PACKAGE,
    RECOVERY_FILE as APP_RECOVERY_FILE,
    _disconnected_main,
    _identity,
    _prepare_awake,
    _require_pass,
)
from jbv1_programming_contract import _exact, _model
from jbv1_fixture import admit_model_copy, copy_model
from jbv1_sweep_write_contract import _table, sweep_write_target
from jbv1_sweep_editor import read_fields
from jbv1_sweep_writes import (
    Navigation,
    Owner,
    SixSlotReplaySession,
    RECOVERY_FILE,
    SCOPE,
)

SNAPSHOT_CHECK = "jbv1_sweep_write_snapshot"
CF_CHECK = "jbv1_sweep_write_cf_setup"
WRITE_CHECK = "jbv1_sweep_definition_write"
WRITE_RESTORE_CHECK = "jbv1_sweep_definition_restoration"
CF_RESTORE_CHECK = "jbv1_sweep_write_cf_restoration"
LIFECYCLE_CHECK = "jbv1_sweep_write_lifecycle"
CACHE_CHECK = "jbv1_sweep_cache_cleanup"
CHECKS = (
    SNAPSHOT_CHECK,
    CF_CHECK,
    WRITE_CHECK,
    WRITE_RESTORE_CHECK,
    CF_RESTORE_CHECK,
    LIFECYCLE_CHECK,
    CACHE_CHECK,
    "jbv1_android_restoration",
)


def assert_restored(runner):
    """Require original protocol and catalog return before app force-stop.

    The shared app recovery owner invokes this guard before returning the app.
    A read-only cache side effect may precede the first intent, so even an empty
    intent list does not substitute for verified original-catalog restoration.
    """
    path = Path(runner.directory) / RECOVERY_FILE
    if not path.exists():
        return "not_needed"
    if path.is_symlink():
        raise Incomplete("six-slot preservation record is linked")
    data = json.loads(path.read_bytes())
    finished = data.get("source_finished", {})
    replay = Path(runner.directory) / "jbv1/replay/behavior_replay_result.json"
    disk = Path(runner.directory) / "jbv1/replay/detector-state.json"
    admit_model_copy(runner.directory, "jbv1-sweep-writes", data.get("original_model"), loader=load_detector_model)
    fixture_copy = Path(runner.directory) / "jbv1-sweep-writes-model.json"
    if (
        runner.replay is not None
        or data.get("schema") != 1
        or data.get("scope") != SCOPE
        or _identity(data.get("binding", {}).get("identity", {}))
        != _identity(runner.expected)
        or any(
            data.get(key) != "verified"
            for key in ("protocol_restoration", "cache_cleanup", "restoration")
        )
        or finished.get("original_full_model_verified") is not True
        or replay.is_symlink()
        or disk.is_symlink()
        or hashlib.sha256(replay.read_bytes()).hexdigest()
        != finished.get("replay_sha256")
        or not _exact(json.loads(disk.read_bytes()), data.get("original_model"))
        or fixture_copy.is_symlink()
        or hashlib.sha256(fixture_copy.read_bytes()).hexdigest()
        != finished.get("fixture_sha256")
        or not _exact(json.loads(fixture_copy.read_bytes()), data.get("original_model"))
    ):
        raise Incomplete(
            "six-slot owner is not independently preserved before app restoration"
        )
    return "verified"


def load_detector_model(value, *, expected_sha256=None):
    """Admit an explicitly supplied canonical six-slot model without padding."""
    path = Path(value).expanduser().absolute()
    if path.is_symlink() or not path.is_file():
        raise ValueError("detector-model must name an original regular JSON file")
    raw = path.read_bytes()
    digest = hashlib.sha256(raw).hexdigest()
    if expected_sha256 is not None and digest != expected_sha256:
        raise ValueError("detector-model input changed after admission")
    expected = [
        {"index": 0, "lowerMHz": 24050, "upperMHz": 24150},
        {"index": 1, "lowerMHz": 34100, "upperMHz": 34200},
        *({"index": i, "lowerMHz": 0, "upperMHz": 0} for i in range(2, 6)),
    ]
    try:
        data = json.loads(raw)
        if not isinstance(data, dict):
            raise ValueError()
        if "original_model" in data:
            if "schemaVersion" in data:
                raise ValueError()
            model, selected = data["original_model"], "original_model envelope"
        else:
            model, selected = data, "canonical detector model"
        model = _model(model)
        if (
            set(model)
            != {
                "schemaVersion",
                "v1Version",
                "mode",
                "mainVolume",
                "mutedVolume",
                "savedMainVolume",
                "savedMutedVolume",
                "userBytes",
                "sweepDefinitions",
            }
            or not _exact(_table(model["sweepDefinitions"]), expected)
            or model["userBytes"] != [127, 255, 255, 255, 255, 255]
            or model["mode"] != 56
        ):
            raise ValueError()
    except (ValueError, TypeError, KeyError) as exc:
        raise ValueError(
            "detector-model must contain the complete selected V4.1038 7F/Advanced-Logic six-slot K+Ka+four-disabled model"
        ) from exc
    return {
        "model": model,
        "source": {
            "path": str(path),
            "sha256": digest,
            "size_bytes": len(raw),
            "format": selected,
            "authority": "caller-supplied controlled six-slot fixture; fresh actual baseline remains required",
        },
    }


def run_sweep_writes(runner):
    """Run six-slot programming with the shared DUT, replay and app owners."""
    if runner.journal is None:
        raise Incomplete("sweep write recipe requires its existing DUT recovery owner")
    baseline = runner.journal.value["baseline"]
    if (
        baseline["device"].get("proxy_ble") is not True
        or baseline["obd"].get("enabled") is not False
        or baseline["slots"].get("enabled") is not False
    ):
        raise Incomplete(
            "sweep writes need saved BLE proxy with OBD and AutoPush disabled"
        )
    supplied = copy_model(runner, "jbv1-sweep-writes", loader=load_detector_model)
    fixture, seed = supplied["source"], supplied["model"]
    backend = getattr(runner.args, "android_observation", "observer")
    digest = getattr(runner.args, "android_observer_apk_sha256", None)
    if backend != "observer" or not digest:
        raise Incomplete(
            "sweep writes require the pinned native full-hierarchy observer"
        )
    device = AndroidDevice.select(
        runner.args.android_serial,
        adb=runner.args.adb or "adb",
        observation_backend=backend,
        observer_apk_sha256=digest,
    )
    info, app = device.info(), device.package_info(PACKAGE)
    if (app.version_name, app.version_code) != SELECTED_APP_BUILD.get():
        raise Incomplete(
            "sweep writes are not admitted for this installed package tuple"
        )
    # Match the proven public startup sequence; the original surface may be
    # Launcher and must never be mistaken for a manually prepared Main screen.
    _prepare_awake(runner, device, info, backend=backend, observer_sha256=digest)
    device.launch(PACKAGE)
    initial = device.snapshot()
    if not _disconnected_main(initial):
        raise Incomplete("sweep writes require a fresh disconnected Main after launch")
    directory = Path(runner.directory) / "jbv1"
    directory.mkdir(mode=0o700, exist_ok=False)
    atomic_json(
        Path(runner.directory) / APP_RECOVERY_FILE,
        {
            "schema": 1,
            "identity": _identity(runner.expected),
            "package": PACKAGE,
            "serial": info.serial,
            "adb": device.adb,
            "version_name": app.version_name,
            "version_code": app.version_code,
            "boot_id": info.boot_id,
            "observation_backend": backend,
            "observer_apk_sha256": digest,
            "baseline": {
                "connected": False,
                "foreground_activity": initial.foreground_activity,
            },
            "settings_intents": [],
            "app_mute_intents": [],
            "restoration": "required",
            "stage": "backed_up",
        },
    )
    fixture_path = Path(runner.directory) / fixture["selected_model_path"]
    proof = {
        "schema": 1,
        "scope": SCOPE,
        "identity": _identity(runner.expected),
        "checks": [],
        "app_lifecycle": [],
        "collection_completed": False,
        "fixture_source": fixture,
    }
    driver = Jbv1Driver(
        device,
        directory / "android",
        session_id="sweep-write-" + str(time.monotonic_ns()),
        package=PACKAGE,
        read_fields=read_fields,
    )
    driver._record(initial, "original_disconnected_main")
    navigation = Navigation(runner, driver, proof, directory / "sweep-writes.json")
    navigation.save()
    runner.plan["jbv1"] = {"proof_file": "jbv1/sweep-writes.json", "scope": SCOPE}
    atomic_json(Path(runner.directory) / "observations.json", runner.plan)
    owner, replay, normal, failure = None, None, None, None
    try:
        inventory = navigation.inventory(
            "original_named_sweep_inventory",
            seed["sweepDefinitions"],
            sweep_write_target(seed),
            cold=False,
        )
        catalog = inventory["catalog_capture"]
        proof["sweep_inventory"] = deepcopy(inventory)
        navigation.save()
        navigation.cold_main("after_original_named_sweep_inventory")
        normal = runner.mode("normal")
        executable = (
            Path(runner.args.replay_executable)
            if getattr(runner.args, "replay_executable", None)
            else Path(__import__("behavior_capture").__file__).resolve().parents[2]
            / "tools/v1replay/.build/v1replay"
        )
        replay = SixSlotReplaySession(
            executable,
            directory / "replay",
            "jbv1-programming",
            authored=jbv1_programming_scenario(),
            detector_volume=seed["mainVolume"],
            original_model=seed,
        )
        atomic_json(replay.out_dir / "detector-state.json", seed)
        proof["seed_sha256"] = hashlib.sha256(
            (replay.out_dir / "detector-state.json").read_bytes()
        ).hexdigest()
        runner.replay = replay
        replay.start()
        proof["initial_idle"] = replay.release_after_idle(3, pump=runner.pump)
        proof["source_complete"] = replay.wait_complete(timeout_s=10, pump=runner.pump)
        hidden_rows = [
            e for e in replay.events if e.get("state") == "advertising_state"
        ]
        hidden = hidden_rows[-1] if hidden_rows else {}
        if (
            any(
                hidden.get(k) is not True
                for k in (
                    "hiddenAfterSubscribe",
                    "hideAfterSubscribeConfigured",
                    "displaySubscribed",
                )
            )
            or hidden.get("advertising") is not False
        ):
            raise Incomplete(
                "six-slot upstream source is not actually hidden before app Connect"
            )
        commands = [
            (i, e)
            for i, e in enumerate(replay.events)
            if e.get("state") == "detector_command"
        ]
        if not commands or not _exact(commands[-1][1].get("modelState"), seed):
            raise Incomplete(
                "pre-Connect callback model differs from the explicit six-slot seed"
            )
        proof.update(
            hidden_upstream=hidden,
            upstream_anchor_index=commands[-1][0],
            upstream_anchor=deepcopy(commands[-1][1]),
            detector_before_phone=deepcopy(seed),
        )
        deadline = time.monotonic_ns() + 90_000_000_000
        index = navigation.connect("sweep_write_initial", deadline_ns=deadline)
        original = navigation.baseline(
            "sweep_write_original",
            after_event_index=index,
            deadline_ns=deadline,
            expected_model=seed,
        )
        if (
            original["wire"]["transport_generation"]
            != commands[-1][1]["transportGeneration"]
        ):
            raise Incomplete("app Connect replaced the actual upstream generation")
        binding = {
            "identity": _identity(runner.expected),
            "serial": info.serial,
            "boot_id": info.boot_id,
            "package": PACKAGE,
            "version_name": app.version_name,
            "version_code": app.version_code,
            "observer_apk_sha256": original["witness"]["observer_apk_sha256"],
        }
        owner = Owner(runner, navigation, original, catalog, binding, index_flag=0x80)
        runner.jbv1_sweep_write_owner = owner
        owner.current()
        proof["checks"].append(
            {
                "check": SNAPSHOT_CHECK,
                "result": "PASS",
                "scope": SCOPE,
                "baseline": deepcopy(original),
                "six_slot_lead": deepcopy(proof["initial_idle"]),
                "evidence": RECOVERY_FILE,
            }
        )
        owner.cf(True)
        owner.write(sweep_write_target(seed))
        owner.write(seed["sweepDefinitions"], restoring=True)
    except BaseException as exc:
        failure = exc
        proof.update(error=type(exc).__name__, reason=str(exc))
        if owner is not None:
            owner.data["collection_error"] = {
                "type": type(exc).__name__,
                "reason": str(exc),
            }
            owner.save()
    finally:
        if owner is not None:
            try:
                owner.restore_live()
            except BaseException as exc:
                failure = failure or exc
                owner.data.update(
                    protocol_restoration="unverified",
                    restoration="unverified",
                    live_restoration_error={
                        "type": type(exc).__name__,
                        "reason": str(exc),
                    },
                )
                owner.save()
        if replay is not None:
            try:
                final = replay.finish(
                    failure is None
                    and owner is not None
                    and owner.data.get("protocol_restoration") == "verified"
                )
                if final.get("graceful_stop_confirmed") is True:
                    runner.replay = None
                proof["replay_sha256"] = hashlib.sha256(
                    (directory / "replay/behavior_replay_result.json").read_bytes()
                ).hexdigest()
                if owner is None:
                    raise Incomplete("source finished before sweep ownership admission")
                if not _exact(
                    json.loads((directory / "replay/detector-state.json").read_text()),
                    seed,
                ):
                    raise Incomplete(
                        "flushed sweep detector model did not return to the full original"
                    )
                sealed = owner.seal_final(proof["replay_sha256"])
                if len(sealed) == 4:
                    for check, result in zip(
                        (CF_CHECK, WRITE_CHECK, WRITE_RESTORE_CHECK, CF_RESTORE_CHECK),
                        sealed,
                    ):
                        proof["checks"].append(
                            {**result, "check": check, "evidence": RECOVERY_FILE}
                        )
                    for result in sealed:
                        _require_pass(result)
                else:
                    raise Incomplete(
                        "six-slot write history lacks the exact four qualified epochs"
                    )
                if final.get("lifecycle_completed") is not True or final.get("errors"):
                    raise Incomplete(
                        "six-slot source lifecycle did not complete cleanly"
                    )
                proof["checks"].append(
                    {
                        "check": LIFECYCLE_CHECK,
                        "result": "PASS",
                        "scope": "finite clear source, graceful full-original flush and immutable pre-stop ownership",
                    }
                )
            except BaseException as exc:
                failure = failure or exc
                proof.update(final_evidence_error=type(exc).__name__ + ": " + str(exc))
        if owner is not None:
            try:
                proof["checks"].append(owner.cleanup_cache())
            except BaseException as exc:
                failure = failure or exc
                proof["checks"].append(
                    {"check": CACHE_CHECK, "result": "INCOMPLETE", "reason": str(exc)}
                )
        if normal is not None:
            try:
                actual = runner.status()
                if any(
                    actual.get(k) != normal.get(k)
                    for k in (
                        "git",
                        "image",
                        "boot",
                        "mode",
                        "slot",
                        "persist",
                        "enabled",
                    )
                ):
                    raise Incomplete(
                        "DUT identity/configuration changed before replay target admission"
                    )
                runner.observe_replay_target()
            except BaseException as exc:
                failure = failure or exc
                proof["target_admission_error"] = str(exc)
        for check in CHECKS[:-1]:
            if not any(e.get("check") == check for e in proof["checks"]):
                proof["checks"].append(
                    {
                        "check": check,
                        "result": "FAIL"
                        if isinstance(failure, BehaviorFailure)
                        else "INCOMPLETE",
                        "reason": str(failure)
                        if failure
                        else "required six-slot sweep evidence absent",
                    }
                )
        proof["collection_completed"] = failure is None
        navigation.save()
        runner.checks.extend(proof["checks"])
    if failure is not None:
        raise failure
    return []
