"""Bind the three K encounters to their shared replay, physical DUT and recording."""
from bisect import bisect_left
import json

from behavior_capture import is_clear_notification, is_idle_notification, terminal_clear_bundle
from behavior_state import Incomplete, RecoveryJournal
from k_volume_recipe import k_volume_input

K_VOLUME_SESSION = "k_volume_continuous_v1"
BUNDLE = "audio-k-volume/phase.json"


def require(condition, reason):
    if not condition:
        raise Incomplete(reason)


def verify_transport(events, log, idle, tail):
    """The human-readable START line alone cannot establish a subscribed central."""
    prefix = "V1REPLAY_EVENT "
    raw = [json.loads(line.split(prefix, 1)[1]) for line in log.splitlines() if prefix in line]
    require(raw == [{k: v for k, v in e.items() if k != "observerHostMonotonicNs"} for e in events],
            "Replay result differs from the original machine-event log")
    times = [row.get("observerHostMonotonicNs") for row in events]
    require(all(type(t) is int and t > 0 for t in times) and times == sorted(times),
            "Replay transport has missing or out-of-order observation times")
    active = subscribed = False
    generation = None
    end = tail["observed_until_ns"]
    for event in events:
        state = event["state"]
        if event.get("hostMonotonicNs", event["observerHostMonotonicNs"]) > end:
            continue
        if state == "session_transport":
            require(generation is None or event.get("active") is True, "Replay transport interrupted")
            active = event.get("active") is True
        elif state == "advertising_state":
            require(generation is None or event.get("displaySubscribed") is True, "Display subscription interrupted")
            subscribed = event.get("displaySubscribed") is True
        elif state == "detector_command":
            current = event.get("transportGeneration")
            require(generation is None or current == generation, "Replay changed transport generation")
            if (event.get("commandID") == 0x41 and event.get("commandHex") == "AADAE64101ACAB"
                    and event.get("accepted") is True and event.get("alertDataRequested") is True):
                if generation is None:
                    require(active and subscribed and type(current) is int and current >= 0
                            and event["hostMonotonicNs"] <= idle["idle_started_ns"],
                            "START must precede the initial idle on a subscribed transport")
                    generation = current
    require(generation is not None and active and subscribed, "Missing uninterrupted subscribed START transport")
    return generation


def verify_encounters(resolved, events, intervals, terminal, generation):
    """Decode accepted K tables, idle boundaries and every ID31 pair independently."""
    samples = k_volume_input()["samples"]
    require(len(resolved["samples"]) == len(samples)
            and [p["phase"] for p in intervals] == [f"external_{n}" for n in range(6)],
            "Incomplete or repeated K recovery encounters")
    requests = [e for e in events if e["state"] == "stimulus_requested"]
    accepted = {(e.get("stimulusSequence"), e.get("emissionOrdinal")): e for e in events
                if e["state"] == "notification_accepted" and e.get("stimulusSequence") is not None}
    checkpoints = [e for e in events if e["state"] == "detector_volume"]
    require([(e.get("replaySecond"), e.get("mainVolume"), e.get("muteVolume")) for e in checkpoints]
            == [(0, 4, 0), (14, 0, 0), (32, 4, 0)], "Missing or incorrect detector volume change")
    for event in checkpoints:
        index = event["replaySecond"] * 3
        position = events.index(event)
        require(position < events.index(requests[index])
                and (index == 0 or position > events.index(requests[index - 1])),
                "Detector volume was changed outside its authored boundary")
    terminal_pair = terminal_clear_bundle(events)
    require(terminal_pair is not None and terminal_pair[0]["hostMonotonicNs"] == terminal["clear_accepted_ns"]
            and terminal_pair[1]["hostMonotonicNs"] == terminal["idle_accepted_ns"]
            and bytes.fromhex(terminal_pair[1]["payloadHex"])[12] == 0x40,
            "K recovery lacks its final volume-four terminal clear and idle")
    last_sequence = 0
    for event in events:
        if event["state"] != "notification_accepted":
            continue
        seq = event.get("stimulusSequence")
        if seq is not None:
            require(last_sequence <= seq, "Overlapping or reordered K notification bundles")
            last_sequence = seq
        elif last_sequence > 0 and bytes.fromhex(event["payloadHex"])[3] in (0x31, 0x43):
            require(last_sequence == len(samples) and (event is terminal_pair[0] or event is terminal_pair[1]),
                    "Unscheduled table or display during the K encounters")
    for index, (actual, authored, request) in enumerate(zip(resolved["samples"], samples, requests, strict=True)):
        volume = authored["detectorVolume"]["main"]
        require(actual["phase"] == f"external_{authored['phaseIndex']}" and actual["offsetSeconds"] == index / 3
                and actual["muted"] is False and actual.get("detectorVolume") == authored["detectorVolume"]
                and request["expected"].get("mainVolume") == volume and request["expected"].get("muteVolume") == 0,
                "Resolved or requested detector volume differs from the K recipe")
        table, display = accepted[index + 1, 0], accepted[index + 1, 1]
        payload = bytes.fromhex(display["payloadHex"])
        require(display["hostMonotonicNs"] >= table["hostMonotonicNs"]
                and len(payload) == 15 and payload[:5] == bytes.fromhex("AAD8EA3109") and payload[12] == volume << 4,
                "Accepted display packet has wrong volume or order")
        if authored["alerts"]:
            row = actual["alerts"]
            require(len(row) == 1 and row[0].get("band") == "k" and row[0].get("direction") == "FRONT"
                    and row[0].get("priority") is True and row[0].get("frequencyMHz") == 24150
                    and row[0].get("strength") == 6 and row[0].get("junk") is False
                    and bytes.fromhex(table["payloadHex"]) == bytes.fromhex("AAD8EA4308115E56B3002480D3AB")
                    and payload[5:10] == bytes.fromhex("06063F2424") and payload[10] & 0x0D == 0x0C,
                    "Accepted K table/display differs from the 24.150 GHz ahead encounter")
        else:
            require(not actual["alerts"] and is_clear_notification(table)
                    and is_idle_notification(display, require_untagged=False),
                    "Encounters lack an independent accepted clear and idle")
    views = []
    for n in (1, 3, 5):
        live = intervals[n]
        first = live["first_stimulus_sequence"]
        tail = terminal
        if n < 5:
            clear_seq = intervals[n + 1]["first_stimulus_sequence"]
            # Stop the capture window before the next encounter can produce any audio.
            tail = {"clear_accepted_ns": accepted[clear_seq, 0]["hostMonotonicNs"],
                    "idle_accepted_ns": accepted[clear_seq, 1]["hostMonotonicNs"],
                    "observed_until_ns": intervals[n + 2]["request_start_ns"]}
        volume_sequence = intervals[n - 1]["first_stimulus_sequence"]
        views.append({"interval": live, "tail": tail, "first_request": requests[first - 1],
                      "first_packet_bundle": [accepted[first, 0], accepted[first, 1]],
                      "volume_display": accepted[volume_sequence, 1],
                      "preceding_idle": intervals[n - 1], "transport_generation": generation})
    return views


def verify_unit(directory, proof, identity, launch_ns, end_ns):
    from behavior_audio_runner import load_json
    journal = RecoveryJournal.load(directory).value
    usb = proof.get("usb_identity")
    require(isinstance(usb, list) and len(usb) == 4 and usb[0] == "serial_number" and bool(usb[1])
            and usb == journal.get("usb_identity") and usb[2:] == [0x303A, 0x1001]
            and all(identity.get(k) and journal["identity"].get(k) == identity[k] for k in ("git", "image")),
            "Continuous K evidence has no matching physical USB board and firmware identity")
    normal = proof["normal_before"]
    require(load_json(directory / f"replay-target-{normal['boot']}.json") == proof["target_capture"],
            "Missing original replay target from the measured normal boot")
    # Reconstruct status lines across arbitrary serial read fragments. A run
    # may have several independent USB log files after mode changes.
    keys = ("git", "image", "boot", "mode", "slot", "persist", "enabled")
    statuses = []
    for path in directory.glob("usb-*.ndjson"):
        require(not path.is_symlink(), "Linked USB status evidence")
        with path.open() as raw:
            _read_statuses(raw, statuses, keys)
    statuses.sort(key=lambda r: r[0])
    before = [row for row in statuses if row[0] <= launch_ns]
    after = [row for row in statuses if row[0] >= end_ns]
    require(before and after and before[-1][1] != after[0][1]
            and all(all(s[k] == normal[k] for k in keys) for t, _, s in statuses
                    if before[-1][0] <= t <= after[0][0]),
            "Original USB statuses do not show one normal boot across all three encounters")



def _read_statuses(raw, statuses, keys):
    pending = b""
    for line in raw:
        record = json.loads(line)
        lines = (pending + bytes.fromhex(record["bytes_hex"])).split(b"\n")
        pending = lines.pop()
        for row in lines:
            if not row.startswith(b"@V1USB1 "):
                continue
            _, nonce, body = row.split(b" ", 2)
            value = json.loads(body)
            if value.get("ok") is True and all(k in value for k in keys):
                statuses.append((record["host_monotonic_ns"], nonce, value))


def load_continuous_cases(directory, plan, cases):
    from behavior_audio_runner import (DETECTOR_MUTE_CRITERION, NOISE_BASELINE_POLICY, POST_PHRASE_POLICY,
                                      file_sha, load_json, validate_audio_evidence)
    session = plan["audio_session"]
    base = directory / "audio-k-volume"
    path = directory / BUNDLE
    require(not base.is_symlink() and session["kind"] == K_VOLUME_SESSION
            and plan["audio_case_set"] == "k-volume" and plan["audio_level_policy"] == "saved_capped_at_50"
            and plan["detector_mute_criterion"] == DETECTOR_MUTE_CRITERION
            and plan["noise_baseline_policy"] == NOISE_BASELINE_POLICY
            and plan["post_phrase_policy"] == POST_PHRASE_POLICY,
            "Missing continuous, saved-level K recording policies")
    proof = load_json(path)
    digest = file_sha(path)
    require(all(r.get("completed") is True and r.get("bundle_file") == BUNDLE
                and r.get("bundle_sha256") == digest for r in [session, *plan["audio"]])
            and type(proof.get("schema")) is int and proof["schema"] == 3 and proof["cases"] == list(cases)
            and proof["identity"] == plan["identity"] and proof["post_phrase_policy"] == POST_PHRASE_POLICY
            and "antlion" in proof["microphone_device"].lower(), "K session, microphone or case identity mismatch")
    proof, samples, clips, delivery = validate_audio_evidence(base, proof, cases[0], plan["identity"],
                                                              settled=True, continuous=True)
    replay = load_json(base / "replay/behavior_replay_result.json")
    log = (base / "replay/v1replay.log").read_text(errors="replace")
    generation = verify_transport(replay["events"], log, proof["idle"], proof["tail"])
    verify_unit(directory, proof, plan["identity"], load_json(base / "replay/launch-intent.json")["host_monotonic_ns"],
                proof["tail"]["observed_until_ns"])
    views = verify_encounters(load_json(base / "replay/replay_scenario.json"), replay["events"],
                              delivery["phase_intervals"], proof["tail"], generation)
    result = {}
    for case, view in zip(cases, views, strict=True):
        cue = {**proof, "case": case, "tail": view["tail"], "preceding_idle": view["preceding_idle"]}
        delivered = {**delivery, "phase_intervals": [view["interval"]],
                     "transport_generation": generation, "volume_display": view["volume_display"]}
        result[case["label"]] = (cue, samples, clips, delivered,
                                 {"events": [view["first_request"], *view["first_packet_bundle"]]})
    return result


def _optical_rows(frames, start, end, observe):
    """Sample the held state well inside each independently bound interval."""
    width = end - start
    require(width > 0, "Missing K camera interval")
    rows = []
    for sample in frames.decoded_samples(start + width // 4, end - width // 4):
        ns = sample["host_monotonic_ns"]
        index = bisect_left(frames.host, ns)
        require(index < len(frames.rows) and frames.host[index] == ns and start < ns < end,
                "Optical sample is outside its original capture interval")
        rows.append({"host_monotonic_ns": ns, "time_s": ns / 1e9, "frame_seq": frames.rows[index]["frame_seq"],
                     "video_pts_seconds": sample["video_pts_seconds"], **observe(sample["rgb"], frames.registration)})
    return rows


def grade_optical_states(before, live, after, reference, *, muted):
    from behavior_visual import _absent, _visible
    def idle(rows, allow_warning):
        matches = [_absent(row, reference, allow_volume_warning=allow_warning)[0] for row in rows]
        return {"result": "PASS" if len(matches) >= 3 and all(m == "absent" for m in matches) else "INCOMPLETE",
                "observed_states": matches, "frames": [row["frame_seq"] for row in rows]}
    def field(row):
        if _visible(row) and row.get("band") and row.get("frequency"):
            return [row["band"], row["frequency"]]
        return None
    identities = [field(row) for row in live]
    good = ["k", "24.150"]
    # Isolated OCR contradictions are unresolved. Three agreeing exposures
    # of a different readable alert are an observable product contradiction.
    wrong = any(x is not None and x != good and x == y == z for x, y, z in
                zip(identities, identities[1:], identities[2:]))
    matched = any(x == y == z == good for x, y, z in zip(identities, identities[1:], identities[2:]))
    clean = all(identity in (None, good) for identity in identities)
    unique = [r["frame_seq"] for r in before + live + after]
    require(unique == sorted(set(unique)), "Stale, repeated or overlapping K camera frames")
    present = {"result": "FAIL" if wrong else "PASS" if matched and clean else "INCOMPLETE",
               "expected": {"band": good[0], "frequency": good[1]}, "observed": identities,
               "frames": [row["frame_seq"] for row in live]}
    return idle(before, muted), present, idle(after, True)


def visual_encounter(frames, proof, delivery, audible):
    from behavior_audio_runner import aggregate
    from behavior_encounter import observe_primary
    from behavior_visual import _reference, _visible, observe_frame, observe_warning_frame
    phase = delivery["phase_intervals"][0]
    tail = proof["tail"]
    muted = proof["case"]["detector"] == 0
    ref_rows = _optical_rows(frames, proof["idle"]["idle_started_ns"], proof["idle"]["release_before_ns"], observe_frame)
    reference, problem = _reference(ref_rows)
    require(reference is not None, problem or "Original connected idle is unreadable")
    before = _optical_rows(frames, proof["preceding_idle"]["start_ns"], phase["request_start_ns"],
                           observe_warning_frame if muted else observe_frame)
    live = _optical_rows(frames, phase["start_ns"], tail["clear_accepted_ns"], observe_primary)
    after = _optical_rows(frames, tail["idle_accepted_ns"], tail["observed_until_ns"],
                          observe_warning_frame if proof["case"]["label"] == "before" else observe_frame)
    idle, onset, clear = grade_optical_states(before, live, after, reference, muted=muted)
    speech = {"result": "PASS", "scope": "detector-muted encounter; independent visible K required"}
    speech_rows = []
    if not muted:
        start = (audible or {}).get("host_onset_bounds_ns", [])
        finish = (audible or {}).get("phrase_completion", {}).get("host_bounds_ns", [])
        window = []
        if start and finish:
            # Only exposures inside *every* possible microphone clock alignment
            # and inside the delivered K encounter corroborate the spoken phrase.
            window = [max(start[1], phase["start_ns"]), min(finish[0], tail["clear_accepted_ns"])]
            if window[1] > window[0]:
                speech_rows = _optical_rows(frames, *window, observe_primary)
        speech = grade_speech_overlap(speech_rows, window)
    return {"result": aggregate([idle["result"], onset["result"], clear["result"], speech["result"]]),
            "capture_id": frames.manifest["capture_id"], "boot": proof["normal_before"]["boot"],
            "preceding_idle": idle, "onset": onset, "clear": clear, "speech_live": speech,
            "scope": "Fresh visible K 24.150 between connected idle states; no onset latency, direction or counter grade"}, {
            "reference": ref_rows, "before": before, "live": live, "after": after, "during_speech": speech_rows}

def grade_speech_overlap(rows, window):
    from behavior_visual import _visible
    matching = [r for r in rows if _visible(r) and r.get("band") == "k" and r.get("frequency") == "24.150"]
    frames = [r["frame_seq"] for r in matching]
    bounded = len(window) == 2 and all(window[0] < r["host_monotonic_ns"] < window[1] for r in rows)
    conflicting = any(_visible(r) and r.get("band") and r.get("band") != "k" or
                      _visible(r) and r.get("frequency") and r.get("frequency") != "24.150" for r in rows)
    passed = bounded and frames == sorted(set(frames)) and len(frames) >= 3 and not conflicting
    return {"result": "PASS" if passed else "INCOMPLETE", "phrase_and_live_interval_ns": window,
            "frames_showing_k_during_speech": frames,
            "scope": "K 24.150 visible during the identified announcement",
            "reason": None if passed else "Missing independent K frames during the identified announcement"}
