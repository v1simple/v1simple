"""Physical laser/count encounters and file-only analysis of the captured speaker output."""
from __future__ import annotations

import hashlib
from pathlib import Path
import re

from behavior_audio import (ASSETS, LASER_COUNT_CLIPS, SAMPLE_RATE, count_reference_observation,
                            laser_count_observation, phrase_observation, reference_clips)
from behavior_capture import terminal_clear_bundle
from behavior_state import Incomplete, RecoveryJournal, atomic_json


LABELS = ("radar_before", "laser_single", "laser_pair_enabled", "laser_pair_disabled", "radar_after")


MIXED_LABELS = ("radar_before", "laser_pair_enabled", "radar_after")


def require(condition, reason):
    if not condition:
        raise Incomplete(reason)


def image_identity(path, git, image):
    raw = Path(path).read_bytes()
    require(len(raw) >= 208 and raw[0] == 0xE9 and raw[32:36] == bytes.fromhex("3254cdab"),
            "Laser-count image is missing the ESP application descriptor")
    elf = raw[176:208].hex()
    require(elf.startswith(image) and git[:7].encode() in raw,
            "Retained application does not contain the selected runtime image and git identities")
    return {"git": git, "image": image, "application_sha256": hashlib.sha256(raw).hexdigest(), "elf_sha256": elf}


def laser_cases(speaker, *, mixed_only=False):
    return tuple({"label": name, "speaker": speaker, "detector": 4, "voice_mode": 1,
                  "announce_count": name != "laser_pair_disabled",
                  "phrase": ("k_count" if name.startswith("radar") else
                             "laser_count" if name == "laser_pair_enabled" else "laser_short")}
                 for name in (MIXED_LABELS if mixed_only else LABELS))


def laser_input(case):
    def row(band, frequency, direction, strength, priority):
        return dict(band=band, frequencyMHz=frequency, direction=direction, strength=strength, priority=priority)
    name = case["label"]
    k_rear = row("k", 24150, "REAR", 6, True)
    laser = row("laser", 0, "FRONT", 8, True)
    prelude = []
    if name.startswith("radar"):
        cue = [row("k", 24150, "FRONT", 6, True), row("ka", 34700, "REAR", 6, False)]
    elif name == "laser_single":
        cue = [laser]
    else:
        prelude = [[k_rear]] * 12
        cue = [laser, {**k_rear, "priority": False}]
    samples = [{"offsetSeconds": index / 3, "phaseIndex": int(index >= len(prelude)),
                "alerts": rows, "muteState": "off"} for index, rows in enumerate(prelude + [cue] * 28)]
    fixture = {"band": "k", "frequencyMHz": 24150, "samples": samples}
    if not name.startswith("radar"):
        fixture["laserDisplayOnly"] = True
    return fixture


def verify_laser_delivery(authored, resolved, events):
    """Independently decode the accepted table and both display planes at every step."""
    masks = {"laser": 1, "ka": 2, "k": 4}
    arrows = {"FRONT": 0x20, "REAR": 0x80}
    strengths = {"k": 0xB3, "ka": 0xAF}
    accepted = {(e["stimulusSequence"], e["emissionOrdinal"]): bytes.fromhex(e["payloadHex"])
                for e in events if e.get("state") == "notification_accepted" and "stimulusSequence" in e
                and e.get("stimulusSequence") is not None}
    # Check the continuous table from the first authored packet to the automatic clear.
    # An intervening untagged clear would invalidate the radar-first witness.
    active = False
    for event in events:
        if event.get("state") != "notification_accepted":
            continue
        if event.get("stimulusSequence") is not None:
            active = True
        elif active and bytes.fromhex(event["payloadHex"])[3] in (0x31, 0x43):
            terminal = terminal_clear_bundle(events)
            require(terminal and event is terminal[0], "Unscheduled table or display broke the continuous encounter")
            break
    for index, (sample, target) in enumerate(zip(resolved["samples"], authored["samples"], strict=True)):
        rows = target["alerts"]
        require(sample["offsetSeconds"] == index / 3 and sample["phase"] == "external_" + str(target["phaseIndex"])
                and sample["muted"] is False and len(sample["alerts"]) == len(rows)
                and all(all(actual.get(k) == v for k, v in row.items())
                        and actual["bandMask"] == masks[row["band"]] and actual["directionMask"] == arrows[row["direction"]]
                        and actual["junk"] is False and not actual.get("photoType")
                        for actual, row in zip(sample["alerts"], rows, strict=True)),
                "Resolved count encounter differs from the authored priority, direction, or radar row")
        priority = rows[0]
        if priority["band"] == "laser":
            require(sample.get("laserDisplayOnly") is True, "The replay did not model an independent display laser")
        radar = [r for r in rows if r["band"] != "laser"]
        for ordinal in range(max(1, len(radar))):
            packet = accepted[index + 1, ordinal]
            payload = bytes(7)
            if radar:
                r = radar[ordinal]
                raw = strengths[r["band"]]
                payload = bytes([(ordinal + 1) << 4 | len(radar), r["frequencyMHz"] >> 8, r["frequencyMHz"] & 255,
                                 raw if r["direction"] == "FRONT" else 0, raw if r["direction"] == "REAR" else 0,
                                 masks[r["band"]] | arrows[r["direction"]], 0x80 if ordinal == 0 else 0])
            require(packet[:5] == bytes.fromhex("AAD8EA4308") and packet[5:-2] == payload,
                    "Accepted radar-only table bytes differ from the expected rows")
        display = accepted[index + 1, max(1, len(radar))]
        glyph = 0x06 if len(rows) == 1 else 0x5B
        plane = masks[priority["band"]] | arrows[priority["direction"]]
        require(display[:5] == bytes.fromhex("AAD8EA3109") and len(display) == 15
                and display[5:10] == bytes([glyph, glyph, (1 << priority["strength"]) - 1, plane, plane])
                and display[10] & 0x0D == 0x0C,
                "Accepted display did not present the expected count, band, direction and unmuted state")


def admitted_onset(row):
    latest = row["audio_origin_bounds_ns"][1] + round(row["start_s"] * 1e9)
    if latest >= row["cue_clear_host_ns"]:
        row.update(result="INCOMPLETE", incomplete=["Phrase onset was outside the verified active cue"])


def _analyze(directory, plan, checks):
    from behavior_audio_runner import acoustic_observation, listening_level, load_json, validate_phase
    firmware = plan["laser_count_firmware"]
    identity = plan["identity"]
    require(firmware["git"].startswith(identity["git"]) and firmware["image"] == identity["image"]
            and firmware["elf_sha256"].startswith(identity["image"])
            and all(re.fullmatch(r"[0-9a-f]{64}", firmware[k]) for k in ("application_sha256", "elf_sha256")),
            "Missing exact application identity")
    journal = RecoveryJournal.load(directory).value
    level = listening_level(journal["baseline"]["backup"]["voiceVolume"])
    mixed_only = plan.get("laser_mixed_only") is True
    labels = MIXED_LABELS if mixed_only else LABELS
    items = plan["audio"]
    require(plan["suite"] == plan["audio_case_set"] == "laser-count"
            and plan["audio_level_policy"] == "saved_capped_at_50"
            and [r["label"] for r in items] == list(labels[:len(items)]), "Laser-count encounter order changed")
    captures, boots, uids = {}, set(), set()
    for case, item in zip(laser_cases(level, mixed_only=mixed_only), items):
        name = case["label"]
        row = checks[name]
        base = directory / ("audio-" + name)
        try:
            proof, samples, _clips, delivery = validate_phase(directory, item, case, identity)
            device = proof["microphone_device"]
            native = load_json(base / "microphone/native_summary.json")
            uid = native.get("device_uid")
            require(isinstance(uid, str) and uid and load_json(base / "microphone/ready.json").get("device_uid") == uid
                    and device == plan["microphone"], "Native microphone readiness and finish identities disagree")
            boot = proof["normal_before"]["boot"]
            require(boot not in boots, "Two acquisitions refer to the same DUT boot")
            boots.add(boot)
            uids.add(uid)
            phases = delivery["phase_intervals"]
            pair = name.startswith("laser_pair")
            require([p["phase"] for p in phases] == (["external_0", "external_1"] if pair else ["external_1"]),
                    "Incomplete ordered acoustic stimulus")
            # Start after acceptance of the priority display as well as the preceding complete table.
            events = load_json(base / "replay/behavior_replay_result.json")["events"]
            def display_anchor(phase):
                seq = phase["first_stimulus_sequence"]
                return max(e["hostMonotonicNs"] for e in events
                           if e.get("stimulusSequence") == seq and e.get("state") == "notification_accepted")
            cue_ns = display_anchor(phases[-1])
            bounds = acoustic_observation(proof, samples, delivery, start=cue_ns)
            row.update(microphone=device, microphone_uid=uid, normal_boot=boot, speaker=level,
                       recording_sha256=proof["artifacts"]["microphone/microphone.wav"],
                       observation_s=[p / SAMPLE_RATE for p in bounds], cue_start_host_ns=cue_ns,
                       cue_clear_host_ns=proof["tail"]["clear_accepted_ns"],
                       audio_origin_bounds_ns=proof["audio_origin_bounds_ns"],
                       observed_until_host_ns=proof["tail"]["observed_until_ns"])
            if pair:
                first_ns = display_anchor(phases[0])
                end_ns = phases[-1]["request_start_ns"]
                interval = acoustic_observation(proof, samples, delivery, start=first_ns, end=end_ns)
                clips, _ = reference_clips(ASSETS, "k_behind")
                witness = phrase_observation(samples, clips, observation=interval, settled_baseline=True)
                row["radar_witness"] = {**witness, "observation_s": [p / SAMPLE_RATE for p in interval],
                                        "host_interval_ns": [first_ns, end_ns]}
                require(witness["result"] == "PASS", "Same-encounter K behind radar witness was not established")
            captures[name] = (samples, bounds)
        except (OSError, KeyError, ValueError, TypeError, RuntimeError, IndexError) as exc:
            row["incomplete"] = [str(exc)]
    require(len(uids) <= 1, "Microphone UID changed between encounters")
    for name in ("radar_before", "radar_after"):
        if name in captures:
            samples, bounds = captures[name]
            ref = count_reference_observation(samples, observation=bounds, clip_names=LASER_COUNT_CLIPS["k_count"])
            checks[name].update(ref)
            if ref["result"] == "PASS":
                checks[name].update(observed_words=list(LASER_COUNT_CLIPS["k_count"]), observed_count=2)
                admitted_onset(checks[name])
    controls = [checks["radar_before"], checks["radar_after"]]
    for name in LABELS[1:-1]:
        if name in captures:
            samples, bounds = captures[name]
            measure = laser_count_observation(samples, observation=bounds, expected_count=name == "laser_pair_enabled",
                                             count_reference=controls)
            checks[name].update(measure)
            if measure["result"] != "INCOMPLETE":
                admitted_onset(checks[name])


def analyze_laser_count(directory, output_directory=None):
    from behavior_audio_runner import load_json
    directory = Path(directory)
    plan_path = directory / "observations.json"
    try:
        plan = load_json(plan_path)
    except (OSError, ValueError, RuntimeError):
        plan = {}
    if not isinstance(plan, dict):
        plan = {}
    labels = MIXED_LABELS if plan.get("laser_mixed_only") is True else LABELS
    checks = {name: {"check": name, "result": "INCOMPLETE", "observed_count": None, "observed_words": [],
                     "incomplete": ["No completed acquisition"], "recording": f"audio-{name}/microphone/microphone.wav"}
              for name in labels}
    try:
        _analyze(directory, plan, checks)
    except (OSError, KeyError, ValueError, TypeError, RuntimeError, IndexError) as exc:
        for row in checks.values():
            row.update(result="INCOMPLETE", incomplete=[str(exc)])
    rows = list(checks.values())
    result = ("INCOMPLETE" if any(row["result"] == "INCOMPLETE" for row in rows)
              else "FAIL" if any(row["result"] == "FAIL" for row in rows) else "PASS")
    atomic_json(Path(output_directory or directory) / "laser-count-result.json",
                {"schema": 1, "identity": plan.get("identity"), "firmware": plan.get("laser_count_firmware"),
                 "microphone": plan.get("microphone"), "checks": rows, "result": result})
    return rows
