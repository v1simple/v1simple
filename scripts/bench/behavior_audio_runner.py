"""Shared speaker encounters, with independently recorded sound and pixels.

The normal parser, coordinator and installed voice clips remain in the path.
Configuration belongs to the caller's recovery journal. This module never
flashes firmware, touches the panel or substitutes a listening acknowledgement.
"""
from __future__ import annotations

import json
import math
from pathlib import Path
import re
import sys
import time

import numpy as np

from behavior_audio import (NOISE_BASELINE_POLICY, NOISE_BASELINE_SAMPLES, NOISE_WARMUP_SAMPLES, fixed_noise_calibration,
                            ANALYSIS_RATE, HOP, MIN_IDENTITY_MARGIN, MicrophoneCapture, SAMPLE_RATE, file_sha, phrase_observation,
                            read_recording, reference_clips, significant_sound_events, silence_limits, silence_observation,
                            verify_native_recording)
from behavior_capture import (CaptureError, RecordedFrames, ReplaySession, accepted_capture_replies, is_idle_notification,
                              terminal_clear_bundle, verified_replay_delivery)
from laser_count_recipe import laser_cases
from k_volume_recipe import k_volume_input
from camera_artifacts import CameraArtifactError
from behavior_mute import CRITERION as DETECTOR_MUTE_CRITERION, grade_post_phrase_speech, grade_suppressed_voice
from behavior_state import Incomplete, atomic_json
from behavior_visual import evaluate_clearance, observe_frame, observe_warning_frame

ROOT = Path(__file__).resolve().parents[2]
ASSETS = ROOT / "tools/freq_audio/mulaw"
POST_PHRASE_POLICY = "voice_only_with_sound_witness_v1"
SPEAKER_ZERO_SOURCE_POLICY = "sound_source_v1"
CASES = (
    {"label": "ka", "phrase": "ka", "band": "Ka", "frequency": 34700, "speaker": 97, "detector": 4},
    {"label": "detector_zero", "phrase": "k", "band": "K", "frequency": 24150, "speaker": 97, "detector": 0},
    {"label": "x", "phrase": "x", "band": "X", "frequency": 10525, "speaker": 97, "detector": 4},
    {"label": "speaker_zero", "phrase": "ka", "band": "Ka", "frequency": 34700, "speaker": 0, "detector": 4},
    {"label": "recovery", "phrase": "ka", "band": "Ka", "frequency": 34700, "speaker": 97, "detector": 4},
)
K_VOLUME_CASES = tuple(
    {"label": label, "phrase": "k", "band": "K", "frequency": 24150, "speaker": 97, "detector": volume}
    for label, volume in (("before", 4), ("detector_zero", 0), ("recovery", 4)))
CASE_SETS = {"audio": CASES, "k-volume": K_VOLUME_CASES}


def listening_level(saved):
    # Respect a quieter saved setting and never bring a muted DUT up for a test.
    require(type(saved) is int and 0 < saved <= 100,
            "Audio qualification needs a nonzero saved DUT voice volume; no volume was raised")
    return min(saved, 50)


def cases_at_level(recipe, level):
    return tuple({**case, "speaker": level if case["speaker"] else 0} for case in CASE_SETS[recipe])


def selected_cases(plan, directory=None):
    """Admit named recipes and exact legacy inventories, never caller-supplied rules."""
    name = plan.get("audio_case_set")
    require(isinstance(plan.get("audio"), list) and all(isinstance(item, dict) for item in plan["audio"]),
            "Recorded audio inventory is missing or malformed")
    labels = tuple(item.get("label") for item in plan.get("audio", []))
    if name is None:
        matches = [key for key, cases in CASE_SETS.items()
                   if labels == tuple(case["label"] for case in cases)]
        require(len(matches) == 1, "Recorded audio cases do not identify a supported recipe")
        name = matches[0]
    require(name in CASE_SETS and labels == tuple(case["label"] for case in CASE_SETS[name]),
            "All ordered cases of the recorded audio recipe are required")
    declared = "noise_baseline_policy" in plan
    require((not declared or plan["noise_baseline_policy"] == NOISE_BASELINE_POLICY) and all(
            ("noise_baseline_policy" in item) == declared and
            (not declared or item["noise_baseline_policy"] == NOISE_BASELINE_POLICY) for item in plan["audio"]),
            "Microphone noise baseline policy is missing, mixed or unknown")
    policy = plan.get("post_phrase_policy")
    require(("post_phrase_policy" not in plan or policy == POST_PHRASE_POLICY)
            and all(("post_phrase_policy" in item) == ("post_phrase_policy" in plan)
                    and item.get("post_phrase_policy") == policy for item in plan["audio"]),
            "Post-announcement measurement policy is missing, mixed or unknown")
    source_policy = plan.get("speaker_zero_source_policy")
    require(("speaker_zero_source_policy" not in plan or
             (name == "audio" and policy == POST_PHRASE_POLICY and source_policy == SPEAKER_ZERO_SOURCE_POLICY))
            and all(("speaker_zero_source_policy" in item) == (source_policy is not None and item["label"] == "speaker_zero")
                    and item.get("speaker_zero_source_policy") == (source_policy if item["label"] == "speaker_zero" else None)
                    for item in plan["audio"]), "Speaker-zero source policy is missing, mixed or unknown")
    if "audio_level_policy" in plan:
        from behavior_state import RecoveryJournal
        require(plan["audio_level_policy"] == "saved_capped_at_50", "Unknown audio level policy")
        saved = RecoveryJournal.load(directory).value["baseline"]["backup"]["voiceVolume"]
        return name, cases_at_level(name, listening_level(saved))
    # Old recordings were made with the original fixed 97/100 recipe.
    return name, CASE_SETS[name]


def audio_check_names(name):
    return tuple("audio_" + case["label"] + suffix for case in CASE_SETS[name]
                 for suffix in ("", "_visual"))
ARTIFACTS = ("replay/audio-input.json", "replay/replay_scenario.json", "replay/behavior_replay_result.json",
             "replay/launch-intent.json", "replay/v1replay.log", "microphone/capture.json",
             "microphone/intent.json", "microphone/microphone.wav", "microphone/ready.json",
             "microphone/native_summary.json", "microphone/audio_timing.ndjson")


def audio_patch(case):
    return {"voiceAlertMode": case.get("voice_mode", 3), "voiceVolume": case["speaker"], "voiceDirectionEnabled": True,
            "announceBogeyCount": case.get("announce_count", False), "announceSecondaryAlerts": False,
            "muteVoiceIfVolZero": True, "alertVolumeFadeEnabled": False,
            "speedMuteEnabled": False, "speedMuteVoice": False, "stealthEnabled": False}


def authored_input(case):
    if "announce_count" in case:
        from laser_count_recipe import laser_input
        return laser_input(case)
    # Twenty-eight repeated live tables span nine seconds. The owned paused
    # session supplies the preceding three-second connected-idle control.
    return {"band": case["band"], "frequencyMHz": case["frequency"], "samples": [
        {"offsetSeconds": index / 3, "strength": 6, "direction": "FRONT", "muteState": "off"}
        for index in range(28)]}


def one_write_readback(http, endpoint, patch, expected, *, read_endpoint=None):
    """A lost response cannot trigger a duplicate mutation."""
    try:
        http.request(endpoint, patch)
    except Exception:
        pass
    actual = http.request(read_endpoint or endpoint)
    if actual != expected:
        raise Incomplete("Audio phase write did not produce its exact authoritative readback: " + endpoint)
    return actual


def configure(runner, case, *, limit_to_current=False):
    runner.mode("maintenance")
    audio = runner.http.request("/api/audio/settings")
    patch = audio_patch(case)
    if "announce_count" in case or limit_to_current:
        require(type(audio.get("voiceVolume")) is int and 0 < case["speaker"] <= min(50, audio["voiceVolume"]),
                "Audio acquisition cannot increase the current DUT voice level")
    runner.journal.audio_intent(audio, patch)
    actual = one_write_readback(runner.http, "/api/audio/settings", patch, {**audio, **patch})
    slots = runner.http.request("/api/autopush/slots")
    runner.journal.autopush_intent(slots, False)
    if slots["enabled"]:
        one_write_readback(runner.http, "/api/autopush/activate",
                           {"slot": slots["activeSlot"], "enable": False}, {**slots, "enabled": False},
                           read_endpoint="/api/autopush/slots")
    slots = runner.http.request("/api/autopush/slots")
    if slots["enabled"] is not False:
        raise Incomplete("Audio phases require AutoPush disabled")
    slot = slots["activeSlot"]
    if slots["slots"][slot]["alertPersist"] != 0:
        runner.journal.validate_persistence_change(slots, slot)
        runner.journal.persistence_intent(slot, 0)
        runner.set_persistence(slot, slots, 0)
        slots = runner.http.request("/api/autopush/slots")
    if slots["slots"][slot]["alertPersist"] != 0:
        raise Incomplete("Audio phases require zero alert persistence")
    runner.http.request("/api/display/preview/clear", {})
    return {"audio": actual, "slots": slots}


def run_audio_cases(runner):
    """Report each audible encounter and retain the originals for final grading."""
    device = getattr(runner.args, "microphone", None)
    if not device or getattr(runner.args, "real_v1_off", False) is not True:
        raise Incomplete("Audio acceptance requires an explicit microphone and real-V1-off admission")
    if runner.args.suite != "laser-count" and (runner.camera is None or runner.capture_finished):
        raise Incomplete("Audio acceptance requires the admitted continuous camera")
    runner.plan["noise_baseline_policy"] = NOISE_BASELINE_POLICY
    runner.plan["audio"] = []
    recipe = "k-volume" if runner.args.suite == "k-volume" else "audio"
    if runner.args.suite == "laser-count":
        recipe = "laser-count"
    runner.plan["audio_case_set"] = recipe
    level = listening_level(runner.journal.value["baseline"]["backup"]["voiceVolume"])
    runner.plan["audio_level_policy"] = "saved_capped_at_50"
    runner.plan["detector_mute_criterion"] = DETECTOR_MUTE_CRITERION
    runner.plan["post_phrase_policy"] = POST_PHRASE_POLICY
    if recipe == "audio":
        runner.plan["speaker_zero_source_policy"] = SPEAKER_ZERO_SOURCE_POLICY
    previous_boot = None
    cases = cases_at_level(recipe, level) if recipe != "laser-count" else laser_cases(
        level, mixed_only=runner.plan.get("laser_mixed_only") is True)
    if recipe == "k-volume":
        collect_k_volume_session(runner, cases, device)
        return []
    for case in cases:
        previous_boot = collect_audio_phase(runner, case, device, previous_boot)
    return []


def collect_audio_phase(runner, case, device, previous_boot):
    label = case["label"]
    directory = runner.directory / ("audio-" + label)
    directory.mkdir(mode=0o700)
    item = {"label": label, "bundle_file": f"audio-{label}/phase.json", "completed": False,
            "noise_baseline_policy": NOISE_BASELINE_POLICY, "post_phrase_policy": runner.plan["post_phrase_policy"]}
    if label == "speaker_zero":
        item["speaker_zero_source_policy"] = runner.plan["speaker_zero_source_policy"]
    runner.plan["audio"].append(item)
    atomic_json(runner.directory / "observations.json", runner.plan)
    proof = record_audio_session(runner, directory, case, device, authored_input(case), previous_boot)
    proof.update(schema=2, case=case)
    if "speaker_zero_source_policy" in item:
        proof["speaker_zero_source_policy"] = item["speaker_zero_source_policy"]
    atomic_json(directory / "phase.json", proof)
    item.update(completed=True, bundle_sha256=file_sha(directory / "phase.json"))
    atomic_json(runner.directory / "observations.json", runner.plan)
    if case["speaker"] and case["detector"] and runner.args.suite != "laser-count":
        # The operator sees the speech measurement before final camera grading.
        observed, samples, clips, delivery = validate_phase(
            runner.directory, item, case, runner.plan["identity"])
        measurement = audible_case(observed, samples, clips, delivery)
        atomic_json(directory / "acoustic-check.json", measurement)
        print(speech_summary(label, case["speaker"], measurement), file=sys.stderr, flush=True)
        if measurement["result"] == "FAIL":
            runner.checks.append({"check": "audio_" + label + "_acoustic_contradiction",
                                  "result": "FAIL", "evidence": f"audio-{label}/acoustic-check.json"})
    return proof["normal_before"]["boot"]


def collect_k_volume_session(runner, cases, device):
    directory = runner.directory / "audio-k-volume"
    directory.mkdir(mode=0o700)
    session = {"kind": "k_volume_continuous_v1", "bundle_file": "audio-k-volume/phase.json",
               "completed": False}
    runner.plan["audio_session"] = session
    items = [{"label": case["label"], "bundle_file": session["bundle_file"], "completed": False,
              "noise_baseline_policy": NOISE_BASELINE_POLICY, "post_phrase_policy": POST_PHRASE_POLICY}
             for case in cases]
    runner.plan["audio"] = items
    atomic_json(runner.directory / "observations.json", runner.plan)
    proof = record_audio_session(runner, directory, cases[0], device, k_volume_input())
    proof.update(schema=3, cases=list(cases), usb_identity=list(runner.link.identity))
    atomic_json(directory / "phase.json", proof)
    digest = file_sha(directory / "phase.json")
    for item in [session, *items]:
        item.update(completed=True, bundle_sha256=digest)
    atomic_json(runner.directory / "observations.json", runner.plan)


def record_audio_session(runner, directory, case, device, scenario, previous_boot=None):
    """One configured normal boot, one replay process, one original recording."""
    configured = configure(runner, case, limit_to_current=runner.args.suite == "k-volume")
    maintenance = runner.status()
    runner.mode("normal")
    normal = runner.status()
    if (normal["mode"] != "normal" or normal["boot"] in (maintenance["boot"], previous_boot)
            or normal["persist"] != 0 or normal["enabled"] is not False):
        raise Incomplete("Audio phase did not enter a fresh normal boot with admitted settings")
    microphone = MicrophoneCapture(directory / "microphone", device)
    microphone_complete = False
    try:
        microphone.start(runner.pump, settled_baseline=True)
        def pump():
            runner.pump()
            problem = microphone.health_problem()
            if problem:
                raise Incomplete(problem)
        # Recorder admission proves real samples; this additional interval
        # precedes even the emulator and supplies the acoustic noise control.
        deadline = time.monotonic() + (NOISE_WARMUP_SAMPLES + NOISE_BASELINE_SAMPLES) / SAMPLE_RATE + .1
        while time.monotonic() < deadline:
            pump()
            time.sleep(.05)
        runner.replay = ReplaySession(ROOT / "tools/v1replay/.build/v1replay",
            directory / "replay", "audio", authored=scenario, detector_volume=case["detector"])
        runner.replay.start()
        idle = runner.replay.release_after_idle(3, pump=pump)
        runner.replay.wait_complete(pump=pump)
        tail = runner.replay.hold_quiet(8, pump=pump)
        after = runner.status()
        if any(after[key] != normal[key] for key in ("git", "image", "boot", "mode", "slot", "persist", "enabled")):
            raise Incomplete("DUT identity or audio configuration changed during the cue")
        replay_result = runner.replay.finish(True)
        if not replay_result["lifecycle_completed"]:
            raise Incomplete("Audio replay did not stop cleanly")
        runner.replay = None
        microphone_complete = True
    finally:
        microphone_result = microphone.finish(microphone_complete)
    if microphone_result["result"] != "CAPTURED":
        raise Incomplete("Audio microphone recording did not finalize")
    # This captures the actual detector session from the preceding normal
    # boot and admits its last-connected address to restoration accounting.
    runner.observe_replay_target()
    target = json.loads((runner.directory / f"replay-target-{normal['boot']}.json").read_text())
    retained = {"audio": runner.http.request("/api/audio/settings"),
                "slots": runner.http.request("/api/autopush/slots")}
    if retained != configured:
        raise Incomplete("Audio phase configuration did not survive the normal boot")
    _, assets = reference_clips(ASSETS, case["phrase"])
    return {"identity": runner.expected,
            "post_phrase_policy": runner.plan["post_phrase_policy"],
            "noise_calibration": fixed_noise_calibration(read_recording(directory / "microphone/microphone.wav")),
            "configured": configured, "retained": retained, "normal_before": normal,
            "normal_after": after, "maintenance_before": maintenance,
            "microphone_device": device, "microphone_ready_ns": microphone.ready_ns,
            "idle": idle, "tail": tail, "target_capture": target,
            "admitted_target": dict(runner.journal.value["replay_target"]),
            "reference_sha256": assets,
            "artifacts": {name: file_sha(directory / name) for name in ARTIFACTS}}


def speech_summary(label, level, result, *, warn_quiet_margin=True):
    detail = [*result["incomplete"], *result["failures"]]
    detail.extend(f"{word['expected']} vs {word['competitor']}"
                  for word in result["clip_identity"] if word["margin"] < MIN_IDENTITY_MARGIN)
    if result["result"] != "PASS" and not detail:
        detail.extend(k for k in ("timely_onset", "phrase_completion") if result[k]["result"] != "PASS")
    # Even an identified phrase cannot support mute when its background alone
    # would require an insensitive threshold. A second reference cannot repair this one.
    rms_limit, ceiling = silence_limits(result["baseline_rms"], result["signal_rms"])
    if warn_quiet_margin and rms_limit > ceiling:
        shortfall = f", {20 * math.log10(rms_limit / ceiling):.1f} dB short" if ceiling > 0 else ""
        detail.append(f"insufficient separation for mute (required quiet RMS {rms_limit:.6f}, "
                      f"maximum {ceiling:.6f}{shortfall})")
    suffix = " — " + ", ".join(detail) if detail else ""
    return (f"Audio {label}: {result['result']} at DUT volume {level}/100, "
            f"{result['signal_noise_db']:.1f} dB speech/background{suffix}")


def require(condition, reason):
    if not condition:
        raise Incomplete(reason)


def load_json(path, limit=8_000_000):
    require(path.is_file() and not path.is_symlink() and path.stat().st_size <= limit,
            "Audio evidence is missing, linked or exceeds its read bound")
    value = json.loads(path.read_text())
    require(isinstance(value, dict), "Audio evidence must contain a JSON object")
    return value


def accepted_display_volume(events, volume):
    displays = []
    for event in events:
        if event.get("state") != "notification_accepted" or event.get("characteristic") != "B2CE":
            continue
        try:
            raw = bytes.fromhex(event.get("payloadHex", ""))
        except (TypeError, ValueError) as error:
            raise Incomplete("Invalid accepted audio packet hex") from error
        if len(raw) < 4 or raw[3] != 0x31:
            continue
        require(len(raw) == 15 and raw[:5] == bytes.fromhex("AAD8EA3109")
                and raw[-1] == 0xAB and raw[-2] == sum(raw[:-2]) % 256,
                "Accepted detector display is not canonical")
        require(raw[12] == volume << 4, "Accepted detector volume differs from the requested audio control")
        displays.append(event)
    require(bool(displays), "No accepted display carries the detector audio control")
    return displays


def validate_phase(directory, item, case, identity):
    label = case["label"]
    require(item.get("label") == label and item.get("completed") is True
            and item.get("bundle_file") == f"audio-{label}/phase.json", "Audio case is incomplete or out of order")
    base = directory / ("audio-" + label)
    require(not base.is_symlink(), "Audio evidence directory must not be linked")
    path = base / "phase.json"
    proof = load_json(path)
    require(file_sha(path) == item.get("bundle_sha256"), "Audio phase metadata hash changed")
    settled = "noise_baseline_policy" in item
    require(type(proof.get("schema")) is int and proof["schema"] == (2 if settled else 1)
            and ("noise_calibration" in proof) == settled
            and (not settled or item["noise_baseline_policy"] == NOISE_BASELINE_POLICY)
            and proof.get("case") == case and proof.get("identity") == identity,
            "Audio phase expectation or firmware identity changed")
    require(("post_phrase_policy" in proof) == ("post_phrase_policy" in item)
            and ("post_phrase_policy" not in proof or proof["post_phrase_policy"] == item["post_phrase_policy"] == POST_PHRASE_POLICY),
            "Post-announcement policy differs from the acquired phase")
    require(("speaker_zero_source_policy" in proof) == ("speaker_zero_source_policy" in item)
            and ("speaker_zero_source_policy" not in proof or
                 (label == "speaker_zero" and proof.get("post_phrase_policy") == POST_PHRASE_POLICY
                  and proof["speaker_zero_source_policy"] == item["speaker_zero_source_policy"] == SPEAKER_ZERO_SOURCE_POLICY)),
            "Speaker-zero source policy differs from the acquired phase")
    return validate_audio_evidence(base, proof, case, identity, settled=settled)


def validate_audio_evidence(base, proof, case, identity, *, settled, continuous=False):
    require(set(proof.get("artifacts", {})) == set(ARTIFACTS), "Audio artifact inventory is incomplete")
    for name in ARTIFACTS:
        artifact = base / name
        require(artifact.is_file() and not artifact.is_symlink() and not artifact.parent.is_symlink()
                and file_sha(artifact) == proof["artifacts"][name], "Audio artifact hash mismatch: " + name)
    authored = k_volume_input() if continuous else authored_input(case)
    require(load_json(base / "replay/audio-input.json") == authored, "Authored audio input changed")
    clips, assets = reference_clips(ASSETS, case["phrase"])
    require(proof.get("reference_sha256") == assets, "Audio reference assets changed")
    configured = proof.get("configured", {})
    require(configured == proof.get("retained") and isinstance(configured.get("audio"), dict),
            "Saved audio configuration was not retained")
    require(all(type(configured["audio"].get(key)) is type(value) and configured["audio"][key] == value
                for key, value in audio_patch(case).items()), "Wrong actual audio settings")
    slots = configured["slots"]
    require(slots["enabled"] is False and slots["slots"][slots["activeSlot"]]["alertPersist"] == 0,
            "AutoPush or persistence invalidates the audio control")
    before, after = proof["normal_before"], proof["normal_after"]
    require(all(before[key] == after[key] for key in ("git", "image", "boot", "mode", "slot", "persist", "enabled"))
            and before["mode"] == "normal" and before["persist"] == 0 and before["enabled"] is False
            and before["slot"] == slots["activeSlot"] and before["git"] == identity["git"]
            and before["image"] == identity["image"] and before["boot"] != proof["maintenance_before"]["boot"],
            "Audio boot identity or runtime configuration is inconsistent")
    target, admitted = proof["target_capture"], proof["admitted_target"]
    provenance = target.get("provenance", {})
    require(target.get("available") is True and provenance.get("capturedBootId") == before["boot"]
            and provenance.get("captureTimedOut") is False
            and type(provenance.get("sessionGeneration")) is int and provenance["sessionGeneration"] > 0
            and isinstance(target.get("address"), str)
            and re.fullmatch(r"[0-9A-F]{2}(?::[0-9A-F]{2}){5}", target["address"])
            and target["address"] == admitted.get("address")
            and admitted.get("captured_boot") == before["boot"]
            and admitted.get("session_generation") == provenance["sessionGeneration"],
            "Audio cue is not bound to the freshly captured replay session")
    replay = load_json(base / "replay/behavior_replay_result.json")
    delivery = verified_replay_delivery(replay, base / "replay/replay_scenario.json")
    require(delivery["completed_runs"] == 1 and delivery["requested_stimuli"] == len(authored["samples"]),
            "Audio phase must contain exactly one complete authored encounter")
    resolved = load_json(base / "replay/replay_scenario.json")
    if "announce_count" in case:
        from laser_count_recipe import verify_laser_delivery
        verify_laser_delivery(authored, resolved, replay["events"])
    elif not continuous:
        for index, sample in enumerate(resolved["samples"]):
            alerts = sample.get("alerts", [])
            require(sample.get("offsetSeconds") == index / 3 and sample.get("muted") is False and len(alerts) == 1
                    and alerts[0].get("frequencyMHz") == case["frequency"] and alerts[0].get("strength") == 6
                    and alerts[0].get("direction") == "FRONT" and alerts[0].get("priority") is True
                    and alerts[0].get("junk") is False, "Resolved audio stimulus differs from its authored control")
    events = replay["events"]
    if not continuous:
        accepted_display_volume(events, case["detector"])
    requests = [row for row in events if row.get("state") == "stimulus_requested"]
    start = requests[0]["requestedHostMonotonicNs"]
    idle, tail = proof["idle"], proof["tail"]
    bundle = terminal_clear_bundle(events)
    require(bundle is not None and bundle[0]["hostMonotonicNs"] == tail["clear_accepted_ns"]
            and bundle[1]["hostMonotonicNs"] == tail["idle_accepted_ns"]
            and tail["observed_until_ns"] - tail["idle_accepted_ns"] >= 8_000_000_000
            and tail.get("later_accepted_notifications") == 0,
            "Audio phase lacks its complete eight-second connected quiet tail")
    require(not any(event.get("state") == "notification_accepted" for event in events[events.index(bundle[1])+1:]),
            "Audio quiet tail contained later notifications")
    active_start = next(index for index, row in enumerate(events) if row.get("state") == "session_transport"
                        and row.get("active") is True)
    # Graceful shutdown may report inactive after the observation endpoint.
    losses = [event for event in events[active_start+1:] if event.get("state") == "session_transport"
              and event.get("active") is False
              and event.get("observerHostMonotonicNs", 0) < tail["observed_until_ns"]]
    require(not losses, "Audio phase lost its connected transport")
    require(any(is_idle_notification(event) and event["hostMonotonicNs"] <= idle["idle_started_ns"]
                for event in events), "Audio phase has no accepted independent idle control")
    capture_replies = accepted_capture_replies(
        [event for event in events if event.get("hostMonotonicNs", idle["idle_started_ns"] + 1)
         <= idle["idle_started_ns"]], case["detector"])
    require(capture_replies is not None and capture_replies == idle.get("capture_replies"),
            "Audio release preceded complete accepted settings-capture replies")
    log = (base / "replay/v1replay.log").read_text(errors="replace")
    require("reqStartAlertData — alert table enabled" in log and "paused" in log,
            "Audio paused readiness lacks its actual START handshake")
    launch = load_json(base / "replay/launch-intent.json")
    command = launch.get("command", [])
    require("bench" in command and "--paused" in command and "--owner-pid" in command
            and "--idle-lead" in command and command[command.index("--idle-lead")+1] == "3"
            and "--volume" in command and command[command.index("--volume")+1] == f'{case["detector"]},0',
            "Audio replay launch was not owned, paused and volume-pinned")
    capture = load_json(base / "microphone/capture.json")
    intent = load_json(base / "microphone/intent.json")
    require(("noise_baseline_policy" in intent) == settled
            and (not settled or intent["noise_baseline_policy"] == NOISE_BASELINE_POLICY),
            "Pre-recording microphone intent differs from the phase noise policy")
    native_ready = load_json(base / "microphone/ready.json")
    require(capture.get("result") == "CAPTURED" and capture.get("collection_completed") is True
            and capture.get("returncode") == 0 and not capture.get("errors")
            and capture.get("recorder_backend") == intent.get("recorder_backend") == "avfoundation_native"
            and capture.get("device") == intent.get("device") == proof["microphone_device"]
            and capture.get("wav_sha256") == proof["artifacts"]["microphone/microphone.wav"],
            "Microphone acquisition is incomplete or its source changed")
    samples = read_recording(base / "microphone/microphone.wav")
    native = verify_native_recording(base / "microphone", len(samples))
    require(capture.get("first_host_ns") == native["first_host_ns"]
            and capture.get("last_host_ns") == native["last_host_ns"]
            and capture.get("native_summary_sha256") == proof["artifacts"]["microphone/native_summary.json"]
            and capture.get("timing_sha256") == proof["artifacts"]["microphone/audio_timing.ndjson"]
            and native.get("device") == proof["microphone_device"]
            and native.get("sample_rate") == SAMPLE_RATE and native.get("channels") == 1
            and native.get("bits_per_channel") == 16
            and abs(len(samples) / SAMPLE_RATE - capture["duration_s"]) < 1 / SAMPLE_RATE,
            "Microphone source timestamps, format, counts or hashes do not match native evidence")
    ready = proof["microphone_ready_ns"]
    require(capture.get("ready_host_ns") == ready
            and native_ready.get("schema_version") == 1 and native_ready.get("event") == "ready"
            and native_ready.get("source_clock") == native["source_clock"]
            and native_ready.get("first_host_ns") == native["first_host_ns"]
            and native_ready.get("ready_host_ns") == native["ready_host_ns"]
            and native_ready.get("device") == native["device"]
            and native_ready.get("source_format") == native["source_format"]
            and native_ready.get("output_format") == {"sample_rate": SAMPLE_RATE, "channels": 1, "bits_per_channel": 16}
            and type(capture.get("ready_media_s")) in (int, float)
            and math.isfinite(capture["ready_media_s"])
            and 0 < capture["ready_media_s"] == native_ready.get("source_duration_s") <= native["source_duration_s"],
            "Microphone admission lacks matching native source readiness")
    timestamps = [capture.get(key) for key in ("started_host_ns", "first_host_ns", "last_host_ns",
                  "stop_requested_host_ns", "finished_host_ns", "ready_host_ns")]
    require(all(type(value) is int and value > 0 for value in timestamps)
            and type(native["ready_host_ns"]) is int and type(native.get("finished_host_ns")) is int
            and capture["started_host_ns"] == intent["started_host_ns"] <= native["first_host_ns"]
            and native["first_host_ns"] + round(capture["ready_media_s"] * 1e9) <= native["ready_host_ns"] <= ready
            and launch["host_monotonic_ns"] - ready >= 2_000_000_000
            and launch["host_monotonic_ns"] <= idle["idle_started_ns"]
            and idle["release_before_ns"] - idle["idle_started_ns"] >= 3_000_000_000
            and idle["release_before_ns"] <= idle["release_after_ns"] <= start
            and start < tail["clear_accepted_ns"] < tail["observed_until_ns"] <= native["last_host_ns"]
            <= native["finished_host_ns"]
            and tail["observed_until_ns"] <= capture["stop_requested_host_ns"]
            <= native["finished_host_ns"] <= capture["finished_host_ns"]
            and capture["stop_requested_host_ns"] - native["last_host_ns"] <= 250_000_000,
            "Microphone baseline, idle, cue or quiet-tail timing is invalid")
    sample_ns = math.ceil(1e9 / SAMPLE_RATE)
    origin = [native["origin_min_host_ns"], native["origin_max_host_ns"]]
    require(all(type(value) is int and value > 0 for value in origin) and origin[0] <= origin[1],
            "Microphone source clock has no bounded origin interval")
    if settled:
        calibration = fixed_noise_calibration(samples)
        end_ns = calibration["graded_samples"][1] * 1_000_000_000 // SAMPLE_RATE
        launch_ns = launch["host_monotonic_ns"]
        transport_ns = events[active_start].get("observerHostMonotonicNs")
        accepted_ns = [e["hostMonotonicNs"] for e in events if e.get("state") == "notification_accepted"]
        require(type(transport_ns) is int and type(launch_ns) is int and launch_ns <= transport_ns <= start
                and accepted_ns and all(type(t) is int and launch_ns <= t for t in accepted_ns),
                "Replay transport or accepted packets predate the recorded microphone calibration boundary")
        require(proof["noise_calibration"] == calibration
                and launch_ns - ready >= end_ns
                and origin[1] + sample_ns + end_ns <= launch_ns <= start,
                "Fixed noise calibration differs from PCM or extends past the first possible replay launch")
    proof["audio_source_origin_bounds_ns"] = origin
    proof["audio_origin_bounds_ns"] = [origin[0] - sample_ns, origin[1] + sample_ns]
    require(proof["audio_origin_bounds_ns"][0] + round(len(samples) / SAMPLE_RATE * 1e9)
            >= tail["observed_until_ns"], "Microphone earliest source end does not cover the quiet tail")
    return proof, samples, clips, delivery


def acoustic_observation(proof, samples, delivery, *, start=None, end=None):
    if start is None:
        start = delivery["phase_intervals"][0]["start_ns"]
    if end is None:
        end = proof["tail"]["observed_until_ns"]
    earliest, latest = proof["audio_origin_bounds_ns"]
    # Both endpoints must be inside the verified host interval for every
    # possible native-clock origin. Keep the pre-replay PCM for noise calibration.
    first = ((start - earliest) * SAMPLE_RATE + 999_999_999) // 1_000_000_000
    last = (end - latest) * SAMPLE_RATE // 1_000_000_000
    require(SAMPLE_RATE * 2 <= first < last <= len(samples),
            "Native audio does not cover the accepted cue and quiet tail")
    return first, last


def audible_case(proof, samples, clips, delivery):
    observation = acoustic_observation(proof, samples, delivery)
    options = {"settled_baseline": True} if proof.get("schema") in (2, 3) else {}
    result = {**phrase_observation(samples, clips, observation=observation, **options),
              "observed_sample_range": list(observation)}
    result.setdefault("phrase_identity", {"result": result["result"],
                      "failures": result.get("failures", []), "incomplete": result.get("incomplete", [])})
    if result["phrase_identity"]["result"] != "PASS":
        # An ambiguous/weak best match still has a numerical offset, but that
        # offset cannot establish when an identified announcement occurred.
        reason = "Timing requires a verified spoken phrase"
        result["timely_onset"] = {"result": "INCOMPLETE", "reason": reason}
        result["phrase_completion"] = {"result": "INCOMPLETE", "reason": reason}
        return result
    if "start_s" not in result or "duration_s" not in result:
        result["timely_onset"] = {"result": "INCOMPLETE", "reason": "No identified first word"}
        result["phrase_completion"] = {"result": "INCOMPLETE", "reason": "No identified phrase end"}
        return result
    feature_ns = math.ceil(HOP / ANALYSIS_RATE * 1e9)
    bounds = [proof["audio_origin_bounds_ns"][0] + round(result["start_s"] * 1e9) - feature_ns,
              proof["audio_origin_bounds_ns"][1] + round(result["start_s"] * 1e9) + feature_ns]
    result = {**result, "host_onset_bounds_ns": bounds,
              "feature_alignment_allowance_ns": feature_ns,
              "timing_kind": "measured source-clock range, output-sample rounding and one feature-hop allowance; not acoustic latency"}
    live_start = delivery["phase_intervals"][0]["start_ns"]
    clear = proof["tail"]["clear_accepted_ns"]
    end_bounds = [value + round(result["duration_s"] * 1e9) for value in bounds]
    # A live-alert phrase must begin before the accepted table clear. Finishing
    # an already started phrase has a separate retained quiet-tail allowance.
    onset_status = ("PASS" if live_start <= bounds[0] and bounds[1] < clear else
                    "FAIL" if bounds[0] >= clear or bounds[1] < live_start else "INCOMPLETE")
    finish_limit = proof["tail"]["observed_until_ns"]
    finish_status = ("PASS" if end_bounds[1] <= finish_limit else
                     "FAIL" if end_bounds[0] > finish_limit else "INCOMPLETE")
    result["timely_onset"] = {"result": onset_status, "start_event": "host accepted first live alert table",
                              "end_event": "microphone matched first word begins",
                              "allowed_host_interval_ns": [live_start, clear], "host_bounds_ns": bounds,
                              "relative_to_live_acceptance_ms": [(value-live_start)/1e6 for value in bounds],
                              "relative_to_first_request_ms": [(value-delivery["phase_intervals"][0]["request_start_ns"])/1e6 for value in bounds],
                              "relative_to_clear_acceptance_ms": [(value-clear)/1e6 for value in bounds],
                              "claim": "accepted host cue interval; no DUT receipt timestamp"}
    result["phrase_completion"] = {"result": finish_status, "start_event": "host accepted table clear",
                                   "end_event": "microphone matched final word ends",
                                   "host_bounds_ns": end_bounds, "finish_deadline_host_ns": finish_limit,
                                   "allowance_after_clear_s": (finish_limit-clear)/1e9,
                                   "basis": "finish within the retained connected quiet tail; not an onset allowance"}
    result["word_evidence"] = [{**word,
        "recording_sample_range": [observation[0] + round(word["feature_start"] * HOP / ANALYSIS_RATE * SAMPLE_RATE),
            observation[0] + round(word["feature_start"] * HOP / ANALYSIS_RATE * SAMPLE_RATE) + len(clip)]}
        for word, clip in zip(result.get("clip_identity", []), clips)]
    speech_status = result["result"]
    if proof.get("post_phrase_policy") == POST_PHRASE_POLICY:
        first_word, second_word = result["word_evidence"][:2]
        source_start = first_word["recording_sample_range"][0]
        source_end = second_word["recording_sample_range"][1]
        tail_start = result["word_evidence"][-1]["recording_sample_range"][1]
        require(observation[0] <= source_start < source_end <= tail_start < observation[1],
                "Physical speech reference or post-announcement samples are outside the admitted interval")
        tail = grade_post_phrase_speech(samples[tail_start:observation[1]], samples[source_start:source_end],
                                        proof["case"]["phrase"],
                                        quiet_limit=result["outside_quiet_rms_limit"])
        result["post_phrase_speech"] = {**tail, "policy": POST_PHRASE_POLICY,
                                       "recording_sample_range": [tail_start, observation[1]],
                                       "physical_reference_samples": [source_start, source_end]}
        # Preserve sound level and exact windows as diagnostics. Phrase identity
        # keeps earlier/overlapping interference, duplicate and weak-voice gates.
        result["incomplete"] = list(result["phrase_identity"]["incomplete"])
        if tail["result"] == "INCOMPLETE":
            result["incomplete"].append(tail["reason"])
        if tail["result"] == "FAIL":
            result["failures"].append(tail["reason"])
        speech_status = tail["result"]
    result["result"] = aggregate((speech_status, onset_status, finish_status))
    return result


def aggregate(statuses):
    statuses = tuple(statuses)
    return "FAIL" if "FAIL" in statuses else "PASS" if statuses and all(s == "PASS" for s in statuses) else "INCOMPLETE"


def silent_case(proof, samples, delivery, positive_controls):
    first, last = acoustic_observation(proof, samples, delivery)
    return {**silence_observation(samples[first:last], positive_controls, sample_offset=first),
            "observed_sample_range": [first, last]}


def detector_mute_policy(plan, *, regrade=False):
    criterion = plan.get("detector_mute_criterion")
    require(criterion in (None, DETECTOR_MUTE_CRITERION), "Unknown detector mute criterion")
    return regrade or criterion == DETECTOR_MUTE_CRITERION


def speaker_zero_source(phase, positive_phases, sound):
    """Distinguish a delivered alert announcement from other measured sound."""
    proof, samples, delivery = phase
    if sound["result"] == "INCOMPLETE" or (sound["result"] == "FAIL" and
            (not sound.get("significant_sound_events") or sound["failures"] != ["sound exceeded the admitted quiet threshold"])):
        return sound
    if len(positive_phases) != 2:
        return {**sound, "acoustic_result": sound["result"], "result": "INCOMPLETE",
                "failures": [], "incomplete": ["Speaker-zero requires the recorded X and Ka recovery controls"]}
    before, after = [positive[0] for positive, _ in positive_phases]
    if ([before["case"]["label"], after["case"]["label"]] != ["x", "recovery"]
            or not 0 < before["case"]["speaker"] == after["case"]["speaker"] <= 50
            or before["tail"]["observed_until_ns"] >= proof["audio_origin_bounds_ns"][0]
            or proof["tail"]["observed_until_ns"] >= after["audio_origin_bounds_ns"][0]
            or any(ref["identity"] != proof["identity"] or ref["microphone_device"] != proof["microphone_device"]
                   or ref["admitted_target"]["address"] != proof["admitted_target"]["address"]
                   or ref["case"]["detector"] != proof["case"]["detector"]
                   or any(observed.get(key, {}).get("result") != "PASS"
                          for key in ("phrase_identity", "timely_onset", "phrase_completion"))
                   for (ref, _, _), observed in positive_phases)):
        return {**sound, "acoustic_result": sound["result"], "acoustic_failures": sound["failures"],
                "result": "INCOMPLETE", "failures": [],
                "incomplete": ["Speaker-zero lacks matching positive controls before and after the muted encounter"]}
    if sound["result"] == "PASS":
        first, last = sound["observed_sample_range"]
        peak_at = first + int(np.argmax(np.abs(samples[first:last])))
        _, ceiling = silence_limits(max(row["baseline_rms"] for _, row in positive_phases),
                                    min(row["signal_rms"] for _, row in positive_phases))
        peak = abs(float(samples[peak_at]))
        sound = {**sound, "speaker_peak_guard": {"recording_sample": peak_at,
                 "recording_time_s": peak_at / SAMPLE_RATE, "absolute_peak": peak,
                 "maximum_discriminating_amplitude": ceiling}}
        if peak <= ceiling:
            return sound
    result = {**sound, "acoustic_result": sound["result"], "acoustic_failures": sound["failures"],
              "speaker_source": "unresolved", "result": "INCOMPLETE", "failures": [],
              "incomplete": ["Above-limit sound was recorded; its source at the speaker or in the room is unresolved"]}
    if sound["result"] == "PASS":
        return result
    clips, assets = reference_clips(ASSETS, proof["case"]["phrase"])
    require(assets == proof["reference_sha256"], "Speaker-zero phrase reference changed")
    match = audible_case(proof, samples, clips, delivery)
    if match["result"] != "PASS":
        return result
    # A separate room burst must not date a much quieter phrase. Require
    # over-limit energy within each of the independently identified words.
    words = match["word_evidence"]
    if len(words) != len(clips):
        return result
    peaks = []
    for word in words:
        start, end = word["recording_sample_range"]
        events, _ = significant_sound_events(samples[start:end], sound["quiet_rms_limit"], sample_offset=start)
        if not events:
            return result
        peaks.append(max(events, key=lambda event: event["peak_window_rms"]))
    witness = {key: match[key] for key in ("phrase_identity", "word_evidence", "timely_onset", "phrase_completion")}
    witness["above_limit_word_peaks"] = peaks
    return {**result, "result": "FAIL", "speaker_source": "matched_alert_phrase", "speaker_phrase_evidence": witness,
            "failures": ["The expected alert announcement was recorded at local speaker zero"], "incomplete": []}


def muted_case(phase, positive_phases, *, speech_suppression):
    """Grade only the detector-zero phase by speech; retain speaker-zero silence."""
    proof, samples, delivery = phase
    if not speech_suppression or proof["case"]["detector"] != 0:
        sound = silent_case(proof, samples, delivery, [measured for _, measured in positive_phases])
        if (proof.get("speaker_zero_source_policy") == SPEAKER_ZERO_SOURCE_POLICY
                and proof.get("post_phrase_policy") == POST_PHRASE_POLICY and proof["case"]["label"] == "speaker_zero"
                and proof["case"]["speaker"] == 0):
            return speaker_zero_source(phase, positive_phases, sound)
        return sound

    first, last = acoustic_observation(proof, samples, delivery)
    controls, witnesses = [], []
    for (reference, pcm, _), result in positive_phases:
        require(result["result"] == "PASS" and reference["case"]["detector"] > 0
                and reference["case"]["speaker"] == proof["case"]["speaker"],
                "Detector mute requires a positive phase at the same DUT speaker volume")
        onset = round(result["start_s"] * SAMPLE_RATE)
        end = round((result["start_s"] + result["duration_s"]) * SAMPLE_RATE)
        admitted_start, admitted_end = result["observed_sample_range"]
        require(admitted_start <= onset < end <= admitted_end <= len(pcm),
                "Speech control is outside its admitted sample bounds")
        label, phrase = reference["case"]["label"], reference["case"]["phrase"]
        controls.append((label, phrase, pcm[onset:end]))
        witnesses.append({"label": label, "phrase": phrase, "sample_range": [onset, end]})
    return {**grade_suppressed_voice(samples[first:last], controls, target=proof["case"]["phrase"],
                                     all_words=proof.get("post_phrase_policy") == POST_PHRASE_POLICY),
            "observed_sample_range": [first, last], "physical_controls": witnesses}


def visual_case(frames, proof):
    detector_zero = proof["case"]["detector"] == 0

    def observations(start, end, observe=observe_frame):
        return [{"time_s": sample["host_monotonic_ns"] / 1e9,
                 "video_pts_seconds": sample["video_pts_seconds"],
                 **observe(sample["rgb"], frames.registration)}
                for sample in frames.decoded_samples(round(start), round(end), step_s=.2)]
    idle = proof["idle"]["idle_started_ns"]
    control = observations(idle + 1_000_000_000, idle + 2_200_000_000)
    clear = proof["tail"]["clear_accepted_ns"]
    observed = observations(clear - 1_200_000_000, clear + 1_700_000_000,
                            observe_warning_frame if detector_zero else observe_frame)
    frequency = f'{proof["case"]["frequency"] / 1000:.3f}'
    result = evaluate_clearance(observed, control, active_window=(clear/1e9-1, clear/1e9-.4),
                               clear_time_s=clear/1e9, persistence_s=0, expected_frequency=frequency,
                               allow_volume_warning=detector_zero)
    return result, {"idle": control, "samples": observed}


def analyze_audio_cases(directory, *, output_directory=None, regrade_detector_mute=False, require_continuous=False):
    """One recipe/grader for live collection and immutable offline reanalysis."""
    directory = Path(directory)
    output = Path(output_directory) if output_directory is not None else directory
    cases, recipe = CASES, "audio"
    acoustic, visual, valid = {}, {}, {}
    phase_evidence = {}
    session_kind = None
    try:
        plan = load_json(directory / "observations.json")
        hint = plan.get("audio_case_set", plan.get("suite"))
        if isinstance(hint, str) and hint in CASE_SETS:
            recipe, cases = hint, CASE_SETS[hint]
        recipe, cases = selected_cases(plan, directory)
        speech_mute = detector_mute_policy(plan, regrade=regrade_detector_mute)
        require(plan.get("capture_completed") is True, "The continuous camera did not finish")
        from behavior_k_volume import K_VOLUME_SESSION, load_continuous_cases
        continuous = None
        if "audio_session" in plan:
            continuous = load_continuous_cases(directory, plan, cases)
            session_kind = K_VOLUME_SESSION
        require(not require_continuous or continuous is not None, "A continuous three-encounter K recording is required")
        try:
            frames, camera_error = RecordedFrames(directory / "camera"), None
        except (OSError, ValueError, TypeError, KeyError, AttributeError, IndexError, Incomplete, CaptureError, CameraArtifactError) as error:
            frames, camera_error = None, str(error) or type(error).__name__
        boot_ids, addresses = set(), set()
        for case, item in zip(cases, plan["audio"]):
            label = case["label"]
            source = (directory / item["bundle_file"]).parent
            if continuous is not None:
                proof, samples, clips, delivery, replay = continuous[label]
            else:
                proof, samples, clips, delivery = validate_phase(directory, item, case, plan["identity"])
                require(proof["normal_before"]["boot"] not in boot_ids, "Audio cases reused a normal boot")
                replay = None
            boot_ids.add(proof["normal_before"]["boot"])
            addresses.add(proof["admitted_target"]["address"])
            require(len(addresses) == 1, "Audio cases changed replay target identity")
            valid[label] = (proof, samples, delivery)
            if case["speaker"] and case["detector"]:
                acoustic[label] = audible_case(proof, samples, clips, delivery)
            try:
                require(frames is not None, camera_error or "Camera evidence is missing")
                if continuous is not None:
                    from behavior_k_volume import visual_encounter
                    visual[label], pixels = visual_encounter(frames, proof, delivery, acoustic.get(label))
                    onset = visual[label]["onset"]
                else:
                    visual[label], pixels = visual_case(frames, proof)
                    visual[label]["clearance_result"] = visual[label]["result"]
                    from behavior_encounter import encounter_onset, encounter_clear, speech_live
                    if replay is None:
                        replay = load_json(source / "replay/behavior_replay_result.json")
                    onset = encounter_onset(frames, proof, delivery, replay=replay,
                        witness_directory=output / f"audio-{label}/witnesses/onset")
                    visual[label].update(onset=onset, result=aggregate((visual[label]["result"], onset["result"])))
                    clear = encounter_clear(frames, proof, delivery, idle_reference=pixels["idle"],
                        witness_directory=output / f"audio-{label}/witnesses/clear")
                    visual[label].update(clear=clear, result=aggregate((visual[label]["result"], clear["result"])))
                    live = ({"result": "INCOMPLETE", "reason": "No verified first-word bounds"}
                            if label in acoustic else
                            {"result": "PASS", "scope": "silent phase; live screen checked independently by onset and clearance"})
                    if label in acoustic and acoustic[label].get("host_onset_bounds_ns"):
                        live = speech_live(frames, proof, acoustic[label]["host_onset_bounds_ns"], idle_reference=pixels["idle"])
                        word_bounds = acoustic[label]["host_onset_bounds_ns"]
                        clear_bounds = clear.get("host_clear_bounds_ns", [None, None])
                        relation = ("FAIL" if clear_bounds[1] is not None and word_bounds[0] >= clear_bounds[1] else
                                    "PASS" if clear_bounds[0] is not None and word_bounds[1] < clear_bounds[0] else "INCOMPLETE")
                        acoustic[label]["camera_live_at_first_word"] = live
                        acoustic[label]["onset_before_optical_clear"] = {"result": relation,
                            "first_word_host_bounds_ns": word_bounds, "optical_clear_host_bounds_ns": clear_bounds,
                            "claim": "separate source-clock intervals for first word and independently visible clear"}
                        acoustic[label]["result"] = aggregate((acoustic[label]["result"], live["result"], relation))
                    visual[label] = {**visual[label],
                        "onset": onset, "clear": clear, "speech_live": live,
                        "result": aggregate((visual[label]["result"], onset["result"], clear["result"], live["result"]))}
            except (OSError, ValueError, TypeError, KeyError, AttributeError, IndexError, StopIteration, Incomplete, CaptureError) as error:
                prior = visual.get(label, {})
                pixels = {}
                missing = {"result": "INCOMPLETE", "reason": str(error) or type(error).__name__}
                onset = prior.get("onset", missing)
                visual[label] = {**prior, "onset": onset, "observation_error": missing,
                    "result": aggregate((prior.get("result", "INCOMPLETE"), "INCOMPLETE"))}
            phase_evidence[label] = {"case": case, "boot": proof["normal_before"],
                "bundle": {"path": str(directory / item["bundle_file"]), "sha256": item["bundle_sha256"]},
                "replay": {"path": str(source / "replay/behavior_replay_result.json"),
                           "sha256": proof["artifacts"]["replay/behavior_replay_result.json"]},
                "microphone": {"path": str(source / "microphone/microphone.wav"),
                               "sha256": proof["artifacts"]["microphone/microphone.wav"], "sample_rate": SAMPLE_RATE},
                "camera": {"directory": str(directory / "camera"), "onset_evidence": f"audio-{label}/onset.json",
                           "clear_evidence": f"audio-{label}/clear.json"}}
            if continuous is not None:
                first, last = acoustic_observation(proof, samples, delivery)
                phase_evidence[label]["microphone"].update(sample_range=[first, last],
                    time_range_s=[first / SAMPLE_RATE, last / SAMPLE_RATE])
                phase_evidence[label]["transport_generation"] = delivery["transport_generation"]
                phase_evidence[label]["volume_display"] = delivery["volume_display"]
            (output / f"audio-{label}").mkdir(mode=0o700, exist_ok=True)
            atomic_json(output / f"audio-{label}/pixels.json", pixels)
            atomic_json(output / f"audio-{label}/onset.json", onset)
            atomic_json(output / f"audio-{label}/clear.json", visual[label].get("clear", {"result": "INCOMPLETE"}))
            atomic_json(output / f"audio-{label}/delivery.json", delivery)
        silence_controls = (("detector_zero", ("before", "recovery")),) if recipe == "k-volume" else (
            ("detector_zero", ("ka", "x")), ("speaker_zero", ("x", "recovery")))
        for label, controls in silence_controls:
            missing = [f"{name} display" for name in (label, *controls) if visual[name]["result"] != "PASS"]
            missing.extend(f"{name} speech" for name in controls if acoustic[name]["result"] != "PASS")
            if missing:
                reason = "Silence requires camera-confirmed live alerts and both positive controls"
                if speech_mute and label == "detector_zero":
                    reason = "Detector-zero voice suppression lacks passing controls (" + ", ".join(missing) + ")"
                acoustic[label] = {"result": "INCOMPLETE", "reason": reason}
            else:
                acoustic[label] = muted_case(valid[label], [(valid[name], acoustic[name]) for name in controls],
                                            speech_suppression=speech_mute)
    except (OSError, ValueError, TypeError, KeyError, AttributeError, IndexError, StopIteration, Incomplete, CaptureError) as error:
        reason = str(error) or type(error).__name__
        for case in cases:
            acoustic.setdefault(case["label"], {"result": "INCOMPLETE", "reason": reason})
            visual.setdefault(case["label"], {"result": "INCOMPLETE", "reason": reason})
    checks = []
    for case in cases:
        label = case["label"]
        checks.extend(({"check": "audio_" + label, **acoustic[label]},
                       {"check": "audio_" + label + "_visual", **visual[label]}))
    original = directory / "result.json"
    try:
        qualification = load_json(original) if original.is_file() else {}
        restoration_error = None
    except (OSError, ValueError, TypeError, Incomplete) as error:
        qualification, restoration_error = {}, str(error)
    report = {"checks": checks, "result": aggregate(row["result"] for row in checks),
              "case_set": recipe, "phases": phase_evidence, "audio_session_kind": session_kind,
              "source_identity": plan.get("identity", {}) if 'plan' in locals() else {},
              "source_observations": {"path": str(directory / "observations.json"),
                  "sha256": file_sha(directory / "observations.json") if (directory / "observations.json").is_file() else None},
              "restoration": {"recorded_status": qualification.get("restoration", "unavailable"),
                  "receipt": str(original), "receipt_sha256": file_sha(original) if original.is_file() else None,
                  "error": restoration_error,
                  "claim": "recorded original configuration-restoration result; no new device operation"},
              "analyzer_sha256": {str(path.relative_to(ROOT)): file_sha(path) for path in (
                  ROOT / "scripts/behavior_bench.py", ROOT / "scripts/bench/behavior_audio_runner.py",
                  ROOT / "scripts/bench/behavior_audio.py", ROOT / "scripts/bench/behavior_mute.py",
                  ROOT / "scripts/bench/behavior_capture.py",
                  ROOT / "scripts/bench/behavior_encounter.py", ROOT / "scripts/bench/behavior_visual.py")},
              "qualification_replaced": False}
    if session_kind is not None:
        for name in ("behavior_k_volume.py", "k_volume_recipe.py"):
            report["analyzer_sha256"]["scripts/bench/" + name] = file_sha(ROOT / "scripts/bench" / name)
    if output_directory is not None:
        report["result"] = aggregate((report["result"], "PASS" if qualification.get("restoration") == "verified" else "INCOMPLETE"))
    parent_receipt = directory.parent / "result.json"
    if parent_receipt.is_file() and original.is_file():
        try:
            parent = load_json(parent_receipt)
            behavior = parent.get("behavior", {})
            require(behavior.get("path") == directory.name + "/result.json"
                    and behavior.get("sha256") == file_sha(original), "Parent qualification does not bind this behavior result")
            returned = parent["original_return"]
            return_path = directory.parent / "board/returned.json"
            require(returned.get("path") == "board/returned.json" and file_sha(return_path) == returned.get("sha256"),
                    "Original equipment-return receipt is missing or changed")
            report["equipment_return"] = {"result": "PASS", "recorded": load_json(return_path), "receipt": str(return_path),
                "receipt_sha256": returned["sha256"], "parent_qualification": str(parent_receipt),
                "parent_sha256": file_sha(parent_receipt)}
        except (OSError, ValueError, TypeError, KeyError, AttributeError, IndexError, Incomplete) as error:
            report["equipment_return"] = {"result": "INCOMPLETE", "reason": str(error)}
            if output_directory is not None:
                report["result"] = aggregate((report["result"], "INCOMPLETE"))
    atomic_json(output / "audio-result.json", report)
    return checks
