"""Native camera onset observations for one verified driver encounter.

Expected content enters comparison only. Pixel decoding shares the registered
readers used by the ordinary behavior and replay benches. The search window is
an analysis bound, never an asserted product response deadline.
"""
from __future__ import annotations

import math

if __package__:
    from .behavior_capture import CaptureError
    from .behavior_visual import _absent, _reference, _visible, _image, observe_frame, observe_registered_frame, observe_warning_frame
    from .read_replay_fields import (orange_mask, read_band, read_counter,
                                     read_direction, registered_pixels)
else:
    from behavior_capture import CaptureError
    from behavior_visual import _absent, _reference, _visible, _image, observe_frame, observe_registered_frame, observe_warning_frame
    from read_replay_fields import (orange_mask, read_band, read_counter,
                                    read_direction, registered_pixels)


ONSET_BEFORE_NS = 50_000_000
ONSET_AFTER_NS = 450_000_000
MAX_NATIVE_GAP_NS = 10_000_000


def observe_primary(rgb, registration):
    """Read primary fields from pixels alone, retaining visibility controls."""
    return observe_registered_primary(registered_pixels(_image(rgb), registration))


def observe_registered_primary(pixels):
    """Share the identical normalized pixels across primary-field readers."""
    observed = observe_registered_frame(pixels)
    orange = orange_mask(pixels)
    return {"frequency": observed["primary_frequency"], "band": read_band(pixels),
            "direction": read_direction(orange), "counter": read_counter(orange),
            "guards": observed["guards"], "activity": observed["activity"],
            "primary_frequency": observed["primary_frequency"], "frequency_grid": observed["frequency_grid"]}


def _witness(row):
    return {key: row[key] for key in ("host_monotonic_ns", "video_pts_seconds",
            "frame_seq", "source_frame", "frequency", "band", "direction", "counter", "guards")
            if key in row}


def _gap(a, b):
    return (b["frame_seq"] != a["frame_seq"] + 1
            or b["host_monotonic_ns"] - a["host_monotonic_ns"] > MAX_NATIVE_GAP_NS)


def _check_rows(rows):
    if len(rows) < 3 or any(
        type(row.get("host_monotonic_ns")) is not int
        or type(row.get("frame_seq")) is not int
        or not isinstance(row.get("video_pts_seconds"), (int, float))
        or not math.isfinite(row["video_pts_seconds"]) for row in rows
    ) or any(b["host_monotonic_ns"] <= a["host_monotonic_ns"]
             or b["frame_seq"] <= a["frame_seq"]
             or b["video_pts_seconds"] <= a["video_pts_seconds"]
             for a, b in zip(rows, rows[1:])):
        raise CaptureError("encounter native observations are missing, unordered or lack source identity")


def grade_onset(rows, expected, request_ns, accepted_ns):
    """Bound first sustained readable fields by adjacent retained exposures.

    Three agreeing exposures reject a one-frame optical false read. A missing
    decisive exposure widens the bound and withdraws complete native precision.
    A complete wrong response is FAIL; unreadable/missing evidence is INCOMPLETE.
    No latency limit is inferred from the duration of the analyzed window.
    """
    if not (type(request_ns) is int and type(accepted_ns) is int
            and 0 < request_ns <= accepted_ns):
        raise ValueError("encounter needs separate valid request and acceptance origins")
    _check_rows(rows)
    missing = [{"preceding_frame": a["frame_seq"], "following_frame": b["frame_seq"],
                "host_bounds_ns": [a["host_monotonic_ns"], b["host_monotonic_ns"]],
                "missing_source_frames": max(0, b["frame_seq"] - a["frame_seq"] - 1)}
               for a, b in zip(rows, rows[1:]) if _gap(a, b)]
    groups = {"band": ("band",), "frequency": ("band", "frequency"),
              "complete_primary": ("band", "frequency", "direction", "counter")}
    observations = {}
    for name, fields in groups.items():
        if any(expected.get(field) is None for field in fields):
            observations[name] = {"result": "INCOMPLETE", "reason": "emitted expected field is unsupported or absent"}
            continue
        matches = [_visible(row) and all(row.get(field) == expected[field] for field in fields) for row in rows]
        first = next((i for i in range(len(rows) - 2) if all(matches[i:i + 3])), None)
        if first is None:
            wrong = None
            wrong_triple = []
            for i in range(len(rows)-2):
                triple = rows[i:i+3]
                tuples = [tuple(row.get(field) for field in fields) for row in triple]
                if (triple[0]["host_monotonic_ns"] >= accepted_ns
                        and all(_visible(row) for row in triple)
                        and all(value is not None for value in tuples[0])
                        and tuples[0] == tuples[1] == tuples[2]
                        and tuples[0] != tuple(expected[field] for field in fields)
                        and not any(_gap(a,b) for a,b in zip(triple,triple[1:]))):
                    wrong = triple[0]
                    wrong_triple = triple
                    break
            observations[name] = {"result": "FAIL" if wrong else "INCOMPLETE",
                "reason": "readable response differs from emitted content" if wrong else
                          "no sustained readable response in the analyzed source window",
                "wrong_readable_exposure": _witness(wrong) if wrong else None,
                "wrong_readable_exposures": [_witness(row) for row in wrong_triple]}
            continue
        seen = rows[first]
        preceding = rows[first - 1] if first else None
        lower = preceding["host_monotonic_ns"] if preceding else None
        upper = seen["host_monotonic_ns"]
        lost = any(_gap(a, b) for a, b in zip(rows[:first + 3], rows[1:first + 3]))
        bounds = [lower, upper]
        causal_unknown = lower is None or lower < request_ns or upper <= request_ns
        observations[name] = {
            "result": "INCOMPLETE" if causal_unknown or lost else "PASS",
            "start_observation": "first emulator replay request",
            "end_observation": "first of three agreeing readable camera exposures",
            "host_onset_bounds_ns": bounds,
            "request_to_readable_ms": [None if value is None else (value-request_ns)/1e6 for value in bounds],
            "accepted_table_to_readable_ms": [None if value is None else (value-accepted_ns)/1e6 for value in bounds],
            "preceding_exposure": _witness(preceding) if preceding else None,
            "first_readable_exposure": _witness(seen),
            "confirmation_exposures": [_witness(row) for row in rows[first+1:first+3]],
            "precision": "widened_missing_exposure" if lost else "no_lower_bound" if preceding is None else
                         "not_attributable_to_requested_encounter" if causal_unknown else "adjacent_native_exposures",
        }
        if preceding is None:
            observations[name]["reason"] = "response was already readable at the first analyzed exposure"
        elif causal_unknown:
            observations[name]["reason"] = "readable response predates or straddles the first replay request; onset cannot be attributed to this encounter"
        elif lost:
            observations[name]["reason"] = "missing native exposure before or at first readable response; timing precision is incomplete"
    outcomes = [value["result"] for value in observations.values()]
    return {"result": "FAIL" if "FAIL" in outcomes else "PASS" if all(value == "PASS" for value in outcomes) else "INCOMPLETE",
            "expected": expected, "request_start_ns": request_ns,
            "accepted_alert_table_ns": accepted_ns,
            "notification_acceptance_is_dut_ack": False,
            "source_frame_range": [rows[0]["frame_seq"], rows[-1]["frame_seq"]],
            "analyzed_host_window_ns": [rows[0]["host_monotonic_ns"], rows[-1]["host_monotonic_ns"]],
            "native_frames_checked": len(rows), "missing_exposures": missing,
            "measurements": observations,
            "timing_scope": "readability on the retained camera exposure clock; no physical BLE receipt or product latency deadline"}


def _save_witnesses(frames, witnesses, directory, observe):
    """Reread only the short span containing selected exact original exposures."""
    from pathlib import Path

    if not witnesses:
        return []
    directory=Path(directory)
    directory.mkdir(mode=0o700,parents=True,exist_ok=True)
    directory=directory.resolve()
    wanted={row["frame_seq"] for row in witnesses}
    indexes={row["frame_seq"]:i for i,row in enumerate(frames.rows)}
    positions=[indexes[sequence] for sequence in wanted]
    first=max(0,min(positions)-1)
    last=min(len(frames.rows)-1,max(positions)+1)
    outputs={sequence:directory/f"frame-{sequence:08d}.png" for sequence in wanted}
    rows=frames.native_observations(frames.host[first],frames.host[last],observe,
                                   allow_missing=True,frame_outputs=outputs)
    saved={row["frame_seq"]:row for row in rows if "saved_frame" in row}
    for witness in witnesses:
        witness["saved_frame"]=saved[witness["frame_seq"]]["saved_frame"]
    return [{key:row[key] for key in ("frame_seq","host_monotonic_ns","video_pts_seconds","saved_frame")}
            for _,row in sorted(saved.items())]


def encounter_onset(frames, proof, delivery, *, replay, witness_directory=None):
    """Analyze the verified first bundle and its native camera transition."""
    request = next(event for event in replay["events"] if event.get("state") == "stimulus_requested")
    phase = delivery["phase_intervals"][0]
    request_ns, accepted_ns = phase["request_start_ns"], phase["start_ns"]
    if request.get("requestedHostMonotonicNs") != request_ns:
        raise CaptureError("encounter request origin differs from verified delivery")
    primary = [alert for alert in request["expected"]["alerts"] if alert.get("priority") is True]
    if len(primary) != 1:
        raise CaptureError("encounter onset requires one emitted primary alert")
    alert = primary[0]
    expected = {"band": alert["band"].lower(), "frequency": f'{alert["frequencyMHz"] / 1000:.3f}',
                "direction": alert["direction"], "counter": request["expected"].get("bogeyCounterChar")}
    start, end = request_ns - ONSET_BEFORE_NS, request_ns + ONSET_AFTER_NS
    rows = frames.native_observations(start, end, observe_primary, allow_missing=True)
    result = grade_onset(rows, expected, request_ns, accepted_ns)
    accepted = [event for event in replay["events"] if event.get("state") == "notification_accepted"
                and event.get("stimulusSequence") == request["stimulusSequence"]]
    result.update({"requested_stimulus": request, "accepted_first_bundle": accepted,
                   "firmware_identity": proof["identity"], "boot": proof["normal_before"]["boot"],
                   "capture_id": frames.manifest["capture_id"],
                   "search_window_relative_to_request_ms": [-50, 450],
                   "observations": rows})
    if witness_directory is not None:
        witnesses = [observation[key] for observation in result["measurements"].values()
                     for key in ("preceding_exposure","first_readable_exposure","wrong_readable_exposure") if observation.get(key)]
        result["image_witnesses"] = _save_witnesses(frames,witnesses,witness_directory,observe_primary)
    return result


def grade_clear(rows, idle_reference, *, table_clear_ns, idle_accepted_ns, allow_volume_warning=False):
    """Bound optical alert disappearance using the ordinary clearance decision."""
    _check_rows(rows)
    if not (type(table_clear_ns) is int and type(idle_accepted_ns) is int
            and 0 < table_clear_ns <= idle_accepted_ns):
        raise ValueError("clear needs ordered table and idle-display acceptance origins")
    reference, problem = _reference(idle_reference)
    if problem:
        return {"result": "INCOMPLETE", "reason": problem}
    classified = [{**row, "alert_presence": _absent(row, reference,
                    allow_volume_warning=allow_volume_warning)[0]} for row in rows]
    first = next((i for i in range(len(classified)-2)
                  if all(row["alert_presence"] == "absent" for row in classified[i:i+3])), None)
    if first is None:
        return {"result": "INCOMPLETE", "reason": "no confirmed clear endpoint in the native analyzed window",
                "observations": classified}
    prior = next((i for i in range(first-1, -1, -1) if classified[i]["alert_presence"] == "present"), None)
    lower = classified[prior]["host_monotonic_ns"] if prior is not None else None
    upper = classified[first]["host_monotonic_ns"]
    lost = any(_gap(a,b) for a,b in zip(classified[:first+3],classified[1:first+3]))
    incomplete = prior is None or lost
    return {"result": "INCOMPLETE" if incomplete else "PASS",
            "start_observation": "host acceptance of the terminal idle display after table clear",
            "end_observation": "first of three camera exposures with all alert regions absent and counter/status guards visible",
            "table_clear_accepted_ns": table_clear_ns, "idle_display_accepted_ns": idle_accepted_ns,
            "host_clear_bounds_ns": [lower, upper],
            "idle_display_acceptance_to_clear_ms": [None if value is None else (value-idle_accepted_ns)/1e6 for value in (lower,upper)],
            "last_present_exposure": classified[prior] if prior is not None else None,
            "preceding_exposure": classified[first-1] if first else None,
            "first_clear_exposure": classified[first],
            "confirmation_exposures": classified[first+1:first+3],
            "source_frame_range": [rows[0]["frame_seq"],rows[-1]["frame_seq"]],
            "native_frames_checked": len(rows),
            "precision": "widened_missing_exposure" if lost else "no_lower_bound" if prior is None else
                         "adjacent_native_exposures" if prior == first-1 else "bounded_through_unreadable_exposures",
            "reason": "missing source exposure or missing preceding live endpoint" if incomplete else None,
            "observations": classified,
            "timing_scope": "camera disappearance interval; independent of host packet acceptance and of physical DUT receipt"}


def encounter_clear(frames, proof, delivery, *, idle_reference=None, witness_directory=None):
    """Read the native terminal clear against an independently visible idle."""
    if idle_reference is None:
        idle = proof["idle"]["idle_started_ns"]
        idle_reference = [{"time_s": row["host_monotonic_ns"]/1e9,
                           **observe_frame(row["rgb"], frames.registration)}
                          for row in frames.decoded_samples(idle+1_000_000_000,idle+2_200_000_000)]
    tail = proof["tail"]
    anchor = tail["idle_accepted_ns"]
    zero = proof["case"]["detector"] == 0
    observe = observe_warning_frame if zero else observe_frame
    rows = frames.native_observations(anchor-ONSET_BEFORE_NS,anchor+ONSET_AFTER_NS,observe,allow_missing=True)
    result = grade_clear(rows,idle_reference,table_clear_ns=tail["clear_accepted_ns"],
                         idle_accepted_ns=anchor,allow_volume_warning=zero)
    result.update({"capture_id":frames.manifest["capture_id"],"boot":proof["normal_before"]["boot"],
                   "search_window_relative_to_idle_display_ms":[-50,450],
                   "notification_acceptance_is_dut_ack":False})
    if witness_directory is not None:
        witnesses = [result[key] for key in ("last_present_exposure","first_clear_exposure") if result.get(key)]
        result["image_witnesses"] = _save_witnesses(frames,witnesses,witness_directory,observe)
    return result


def speech_live(frames, proof, onset_bounds_ns, *, idle_reference=None):
    """Require the identified first word's whole clock interval to show the alert."""
    if not (isinstance(onset_bounds_ns, (list,tuple)) and len(onset_bounds_ns) == 2
            and all(type(value) is int for value in onset_bounds_ns)
            and 0 < onset_bounds_ns[0] <= onset_bounds_ns[1]):
        raise ValueError("speech live evidence requires bounded integer first-word times")
    low, high = onset_bounds_ns
    rows = frames.native_observations(low-20_000_000,high+20_000_000,observe_primary,allow_missing=True)
    _check_rows(rows)
    left = next((i for i in range(len(rows)-1,-1,-1) if rows[i]["host_monotonic_ns"] <= low), None)
    right = next((i for i,row in enumerate(rows) if row["host_monotonic_ns"] >= high), None)
    if left is None or right is None:
        return {"result":"INCOMPLETE","reason":"native exposures do not bracket the first-word clock interval"}
    selected = rows[left:right+1]
    if idle_reference is None:
        idle=proof["idle"]["idle_started_ns"]
        idle_reference=[{"time_s":row["host_monotonic_ns"]/1e9,
                         **observe_frame(row["rgb"],frames.registration)}
                        for row in frames.decoded_samples(idle+1_000_000_000,idle+2_200_000_000)]
    reference,problem=_reference(idle_reference)
    expected={"band":proof["case"]["band"].lower(),
              "frequency":f'{proof["case"]["frequency"]/1000:.3f}',"direction":"FRONT","counter":"1"}
    failures,incomplete=[],[]
    if problem:
        incomplete.append(problem)
    for row in selected:
        if not _visible(row):
            incomplete.append({"frame_seq":row["frame_seq"],"reason":"counter/status visibility guards missing"})
        elif all(row[field] == value for field,value in expected.items()):
            row["live_state"]="expected_primary"
        elif any(row[field] is not None and row[field] != value for field,value in expected.items()):
            failures.append({"frame_seq":row["frame_seq"],"reason":"readable primary content differs during first-word interval"})
        elif reference is not None and _absent(row,reference)[0] == "absent":
            failures.append({"frame_seq":row["frame_seq"],"reason":"alert is visibly absent during first-word interval"})
        else:
            incomplete.append({"frame_seq":row["frame_seq"],"reason":"primary content is unreadable during first-word interval"})
    if any(_gap(a,b) for a,b in zip(selected,selected[1:])):
        incomplete.append("missing native exposure during the first-word interval")
    return {"result":"FAIL" if failures else "INCOMPLETE" if incomplete else "PASS",
            "failures":failures,"incomplete":incomplete,"expected":expected,
            "first_word_bounds_ns":list(onset_bounds_ns),"source_frame_range":[selected[0]["frame_seq"],selected[-1]["frame_seq"]],
            "observations":selected,"start_observation":"microphone first-word source-clock lower bound",
            "end_observation":"microphone first-word source-clock upper bound",
            "timing_scope":"independent camera observations bracket the complete acoustic onset interval"}
