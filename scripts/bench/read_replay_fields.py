#!/usr/bin/env python3
"""Read visible radar fields from replay video and compare with replay stimuli.

Supported view: the registered 1280x720 bench camera with the current
seven-segment frequency/counter and built-in secondary-card font layouts.
This reader handles stable, unmuted K/Ka/X radar states and Photo subtypes on
secondary cards. It reports unsupported or unreadable frames explicitly;
the pixel reader never receives expectations.
Requires ffmpeg, numpy, and Pillow. It does not alter capture artifacts.
"""

from __future__ import annotations

import argparse
import bisect
from collections import Counter
import hashlib
import json
import math
import re
import shutil
import subprocess
import sys
from pathlib import Path

import numpy as np
from PIL import Image

if __package__:
    from .camera_artifacts import (
        CameraArtifactError, resolve_manifest_artifact, validate_capture_manifest, verify_capture_files,
    )
else:
    from camera_artifacts import (
        CameraArtifactError, resolve_manifest_artifact, validate_capture_manifest, verify_capture_files,
    )


# Order: top, middle, bottom, upper left, upper right, lower left, lower right.
DIGITS = {
    (1, 0, 1, 1, 1, 1, 1): "0",
    (1, 1, 1, 0, 1, 1, 0): "2",
    (1, 1, 1, 0, 1, 0, 1): "3",
    (0, 1, 0, 1, 1, 0, 1): "4",
    (1, 1, 1, 1, 0, 0, 1): "5",
    (1, 1, 1, 1, 0, 1, 1): "6",
    (1, 0, 0, 0, 1, 0, 1): "7",
    (1, 1, 1, 1, 1, 1, 1): "8",
    (1, 1, 1, 1, 1, 0, 1): "9",
}
PTS_TIME = re.compile(r"\bn:\s*0\s+pts:\s*-?\d+\s+pts_time:([\d.]+)")

# The card renderer uses the classic 5x7 GFX font at text size 2. These are
# the needed glyph columns from its glcdfont.h, not captured image samples.
CARD_GLYPHS = {
    "0": (0x3E, 0x51, 0x49, 0x45, 0x3E), "1": (0, 0x42, 0x7F, 0x40, 0),
    "2": (0x72, 0x49, 0x49, 0x49, 0x46), "3": (0x21, 0x41, 0x49, 0x4D, 0x33),
    "4": (0x18, 0x14, 0x12, 0x7F, 0x10), "5": (0x27, 0x45, 0x45, 0x45, 0x39),
    "6": (0x3C, 0x4A, 0x49, 0x49, 0x31), "7": (0x41, 0x21, 0x11, 0x09, 0x07),
    "8": (0x36, 0x49, 0x49, 0x49, 0x36), "9": (0x46, 0x49, 0x49, 0x29, 0x1E),
    ".": (0, 0, 0x60, 0x60, 0),
    "A": (0x7C, 0x12, 0x11, 0x12, 0x7C), "C": (0x3E, 0x41, 0x41, 0x41, 0x22),
    "D": (0x7F, 0x41, 0x41, 0x41, 0x3E), "E": (0x7F, 0x49, 0x49, 0x49, 0x41),
    "H": (0x7F, 0x08, 0x08, 0x08, 0x7F), "I": (0, 0x41, 0x7F, 0x41, 0),
    "K": (0x7F, 0x08, 0x14, 0x22, 0x41), "L": (0x7F, 0x40, 0x40, 0x40, 0x40),
    "M": (0x7F, 0x02, 0x1C, 0x02, 0x7F), "N": (0x7F, 0x04, 0x08, 0x10, 0x7F),
    "O": (0x3E, 0x41, 0x41, 0x41, 0x3E), "P": (0x7F, 0x09, 0x09, 0x09, 0x06),
    "R": (0x7F, 0x09, 0x19, 0x29, 0x46), "T": (0x03, 0x01, 0x7F, 0x01, 0x03),
}
PHOTO_LABELS = {1: "MRCT", 2: "3D", 3: "3DHD", 4: "HALO", 5: "NK7", 6: "EKIN", 7: "RT4",
                255: "PHOTO"}
PHOTO_CANDIDATES = tuple(PHOTO_LABELS.values()) + tuple(f"P{x}" for x in range(8, 16))

# The field rectangles and glyph sizes below were calibrated in this camera
# pose. Map each run's registered display crop into that same coordinate system
# before reading pixels. These are geometry measurements, not expected text.
READER_REFERENCE_CROP = (0.13584776, 0.18375252, 0.81380837, 0.59470611)


def registered_pixels(rgb, registration):
    """Normalize a captured frame to the reader's calibrated display pose."""
    if rgb.shape != (720, 1280, 3):
        raise ValueError("unsupported camera geometry")
    transform = registration.get("transform", {})
    crop = transform.get("crop_fractions")
    if (registration.get("result") != "PASS" or
            transform.get("kind") != "dynamic_similarity" or
            not isinstance(crop, (list, tuple)) or len(crop) != 4 or
            any(isinstance(value, bool) or not isinstance(value, (int, float)) or
                not math.isfinite(value) for value in crop)):
        raise ValueError("camera registration has no supported display transform")
    x, y, width, height = crop
    if x < 0 or y < 0 or width <= 0 or height <= 0 or x + width > 1 or y + height > 1:
        raise ValueError("registered display crop is outside the camera frame")
    reference_x, reference_y, reference_width, reference_height = READER_REFERENCE_CROP
    scale_x, scale_y = width / reference_width, height / reference_height
    # Pillow's affine coefficients map destination pixels to source pixels.
    return np.asarray(Image.fromarray(rgb).transform(
        (1280, 720), Image.Transform.AFFINE,
        (scale_x, 0, 1280 * (x - scale_x * reference_x),
         0, scale_y, 720 * (y - scale_y * reference_y)),
        resample=Image.Resampling.BILINEAR))


def card_templates():
    templates = {}
    for character, columns in CARD_GLYPHS.items():
        pixels = np.array([[(columns[x] >> y) & 1 for x in range(5)] for y in range(7)], dtype=np.uint8)
        doubled = np.repeat(np.repeat(pixels, 2, axis=0), 2, axis=1) * 255
        templates[character] = np.asarray(Image.fromarray(doubled).resize(
            (16, 24), Image.Resampling.BILINEAR)) > 80
    return templates


CARD_TEMPLATES = card_templates()


def ndjson(path):
    with path.open() as source:
        for line in source:
            yield json.loads(line)


def runs(indices):
    result = []
    for value in indices:
        index = int(value)
        if not result or index > result[-1][-1] + 1:
            result.append([index])
        else:
            result[-1].append(index)
    return result


def orange_mask(rgb):
    red, green, blue = (rgb[:, :, channel].astype(np.int16) for channel in range(3))
    return (red > 100) & (red * 4 > green * 5) & (green * 2 > blue * 3) & (green > 30)


def seven_segment(mask):
    """Decode a tightly cropped, lit seven-segment glyph; None means unreadable."""
    height, width = mask.shape
    if height < 40:
        return None
    if width < 25:
        return "1" if height >= 55 else None

    def lit(y0, y1, x0, x1):
        part = mask[int(height * y0):max(int(height * y1), int(height * y0) + 1),
                    int(width * x0):max(int(width * x1), int(width * x0) + 1)]
        return int(part.mean() > .30)

    bits = (lit(0, .13, .15, .85), lit(.43, .57, .15, .85),
            lit(.87, 1, .15, .85), lit(.14, .43, 0, .30),
            lit(.14, .43, .70, 1), lit(.57, .86, 0, .30),
            lit(.57, .86, .70, 1))
    return DIGITS.get(bits)


def read_frequency(mask):
    # Coordinates describe field placement, never the expected characters.
    area = mask[250:365, 450:850]
    components = runs(np.flatnonzero(area.sum(axis=0) > 4))
    symbols = []
    for component in components:
        left, right = component[0], component[-1] + 1
        column = area[:, left:right]
        if column.sum() < 80:  # isolated sensor/color noise
            continue
        rows = np.flatnonzero(column.sum(axis=1))
        glyph = column[rows[0]:rows[-1] + 1]
        if glyph.shape[0] < 40:
            symbols.append(".")
        else:
            symbols.append(seven_segment(glyph) or "?")
    value = "".join(symbols)
    return value if re.fullmatch(r"\d\d\.\d\d\d", value) else None


def read_counter(mask):
    area = mask[188:278, 240:310]
    ys, xs = np.where(area)
    if not len(xs):
        return None
    glyph = area[ys.min():ys.max() + 1, xs.min():xs.max() + 1]
    return seven_segment(glyph)


def read_band(rgb):
    bright = np.max(rgb, axis=2) > 120
    votes = {
        "ka": int(bright[250:322, 320:420].sum()),
        "k": int(bright[319:389, 320:395].sum()),
        "x": int(bright[389:459, 320:395].sum()),
    }
    winner = max(votes, key=votes.get)
    other = max(value for key, value in votes.items() if key != winner)
    return winner if votes[winner] > 600 and votes[winner] > 3 * other else None


def read_direction(mask):
    votes = {
        "FRONT": int(mask[182:302, 995:1188].sum()),
        "SIDE": int(mask[302:368, 995:1188].sum()),
        "REAR": int(mask[368:419, 995:1188].sum()),
    }
    winner = max(votes, key=votes.get)
    other = max(value for key, value in votes.items() if key != winner)
    return winner if votes[winner] > 2500 and votes[winner] > 2 * other else None


def card_match_score(observed, template):
    both = int((observed & template).sum())
    extra = int((observed & ~template).sum())
    missing = int((~observed & template).sum())
    return 2 * both / (2 * both + extra + missing + 1e-9)


def read_card_frequency(rgb, slot):
    """Return (visible, frequency); glyph fitting never sees an expected value."""
    if slot not in (0, 1):
        raise ValueError("unsupported secondary-card slot")
    start, stop = ((482, 513) if slot == 0 else (731, 758))
    text = rgb[382:413, start:stop + 120]
    white = np.all(text > 110, axis=2)
    if int(white.sum()) < 150:
        return False, None
    # Translation and character pitch are camera registration parameters. Fit
    # them from observed glyphs, then decode each position from font geometry.
    bright = np.all(rgb > 110, axis=2)
    # Every pose below reuses overlapping 24x16 cells. Score all of those
    # exact cells once, retaining the scalar Dice arithmetic and lexical ties.
    last_x = round(stop - 1 + 5 * 19.5)
    cells = np.lib.stride_tricks.sliding_window_view(bright[383:413, start:last_x + 16], (24, 16))
    characters_by_rank = "9876543210."
    templates = np.stack([CARD_TEMPLATES[character] for character in characters_by_rank])
    overlaps = (cells[:, :, None, :, :] & templates[None, None, :, :, :]).sum(axis=(-1, -2))
    totals = cells.sum(axis=(-1, -2))[:, :, None] + templates.sum(axis=(-1, -2))[None, None, :]
    scores = 2 * overlaps / (totals + 1e-9)
    digit_choices = np.argmax(scores[:, :, :10], axis=2)
    digit_scores = np.take_along_axis(scores, digit_choices[:, :, None], axis=2)[:, :, 0]
    best = (-1., None, 0.)
    for y in range(383, 390):
        for x0 in range(start, stop):
            for pitch in (19., 19.25, 19.5):
                score = 0.
                smallest = 1.
                characters = []
                for index in range(6):
                    x = round(x0 + index * pitch)
                    if index == 2:
                        glyph_score, character = float(scores[y - 383, x - start, 10]), "."
                    else:
                        glyph_score = float(digit_scores[y - 383, x - start])
                        character = characters_by_rank[int(digit_choices[y - 383, x - start])]
                    score += glyph_score
                    smallest = min(smallest, glyph_score)
                    characters.append(character)
                average = score / 6
                if average > best[0]:
                    best = (average, "".join(characters), smallest)
    return True, best[1] if best[0] >= .75 and best[2] >= .60 else None


def read_card_photo_label(rgb, slot):
    start, stop, right = ((458, 466, 629) if slot == 0 else (705, 713, 876))
    bright = np.max(rgb, axis=2) > 110
    if int(bright[382:413, start:right].sum()) < 80:
        return None
    best = (-1., None, 0.)
    for y in (383, 384, 385, 386):
        for x0 in range(start, stop):
            for pitch in (19., 19.25, 19.5):
                for label in PHOTO_CANDIDATES:
                    tail = round(x0 + len(label) * pitch)
                    if int(bright[y:y + 24, tail:right].sum()) > 50:
                        continue
                    scores = [card_match_score(bright[y:y + 24,
                                                      round(x0 + index * pitch):round(x0 + index * pitch) + 16],
                                               CARD_TEMPLATES[character])
                              for index, character in enumerate(label)]
                    average = sum(scores) / len(scores)
                    if average > best[0]:
                        best = (average, label, min(scores))
    return best[1] if best[0] >= .75 and best[2] >= .60 else None


def read_card_direction(rgb, slot):
    left = 418 if slot == 0 else 665
    white = np.all(rgb[381:414, left:left + 32] > 110, axis=2)
    ys, xs = np.where(white)
    if len(xs) < 100:
        return None
    rows = white[ys.min():ys.max() + 1, xs.min():xs.max() + 1].sum(axis=1)
    if len(rows) <= 10:
        return "SIDE"
    if len(rows) < 17:
        return None
    return "REAR" if rows[:4].mean() > 2 * rows[-4:].mean() else "FRONT"


def read_pixels(rgb):
    """Observed fields only. No stimulus or expected state enters here."""
    if rgb.shape != (720, 1280, 3):
        raise ValueError("unsupported camera geometry")
    orange = orange_mask(rgb)
    cards = []
    card_activity = []
    for slot in (0, 1):
        visible, frequency = read_card_frequency(rgb, slot)
        direction = read_card_direction(rgb, slot)
        label = None if frequency is not None else read_card_photo_label(rgb, slot)
        left = 410 if slot == 0 else 655
        activity = int((np.max(rgb[378:455, left:left + 225], axis=2) >= 35).sum())
        card_activity.append(activity)
        # The same 180-pixel empty-card allowance is used by the behavior
        # clearance reader. Gray text or a remnant must remain visible even
        # when neither its glyphs nor its arrow can be identified.
        cards.append((activity > 180 or visible or direction is not None or label is not None,
                      frequency or label, direction))
    return {"frequency": read_frequency(orange), "band": read_band(rgb),
            "direction": read_direction(orange), "counter": read_counter(orange), "cards": cards,
            "cardActivityPixels": card_activity}


def frame_at(video, when):
    command = ["ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "info",
               "-ss", f"{when:.6f}", "-i", str(video), "-frames:v", "1",
               "-vf", "showinfo", "-pix_fmt", "rgb24", "-f", "rawvideo", "-"]
    result = subprocess.run(command, check=True, capture_output=True)
    match = PTS_TIME.search(result.stderr.decode(errors="replace"))
    if not match or len(result.stdout) != 1280 * 720 * 3:
        raise ValueError("camera frame could not be decoded at stimulus time")
    actual = when + float(match.group(1))
    if abs(actual - when) > .020:
        raise ValueError("decoded camera frame is more than 20 ms from selection")
    return actual, np.frombuffer(result.stdout, dtype=np.uint8).reshape((720, 1280, 3))


def expectation(stimulus):
    state = stimulus["expected"]
    active = [alert for alert in state["alerts"] if alert["priority"]]
    if (len(active) != 1 or state["muted"] or active[0].get("photoType") or
            state["bogeyCounterChar"] not in "123P" or active[0]["band"] not in ("k", "ka", "x")):
        return None
    alert = active[0]
    return {"frequency": f"{alert['frequencyMHz'] / 1000:.3f}", "band": alert["band"],
            "direction": alert["direction"],
            "counter": state["bogeyCounterChar"] if state["bogeyCounterChar"] in "123" else None}


def secondary_identities(stimulus):
    return sorted(((PHOTO_LABELS.get(alert.get("photoType"), f"P{alert['photoType']}")
                    if alert.get("photoType") else f"{alert['frequencyMHz'] / 1000:.3f}"),
                   alert["direction"])
                  for alert in stimulus["expected"]["alerts"]
                  if not alert["priority"] and alert["band"] in ("k", "ka", "x", "ku"))


def card_retention_context(run, contract, stimuli):
    """Bound lawful gray-card grace from retained configuration and acceptance.

    This does not reconstruct renderer card order. After all removed alerts
    have outlived their possible grace, only the live secondary multiset is
    allowed. Missing legacy inputs cannot imply zero persistence.
    """
    allowance_ns = 350_000_000  # Existing behavior-bench optical observation allowance.
    persistence, accepted = None, {}
    metadata = {"configuredPersistenceSeconds": None, "opticalObservationAllowanceSeconds": .35,
                "configurationIntegrity": "legacy-unavailable", "deliveryIntegrity": "legacy-unavailable"}
    if "presentation_snapshot" in contract:
        snapshot = json.loads(verified_replay_artifact(run, contract["presentation_snapshot"]))
        slot = None
        try:
            slot = snapshot["runtime_selection"]["presentation_policy_slot"]
            slots = snapshot["configuration"]["auto_push"]["slots"]
            selected = [item for item in slots if item.get("slot") == slot]
            persistence = selected[0]["alert_persistence_seconds"] if len(selected) == 1 else None
        except (KeyError, TypeError, AttributeError):
            persistence = None
        if type(slot) is not int or type(persistence) is not int or persistence < 0:
            raise ValueError("replay presentation snapshot has no configured card persistence")
        metadata.update(configuredPersistenceSeconds=persistence, configurationIntegrity="verified",
                        presentationSnapshotSha256=contract["presentation_snapshot"]["sha256"])
    if "notification_delivery" in contract:
        data = verified_replay_artifact(run, contract["notification_delivery"])
        for raw in data.splitlines():
            event = json.loads(raw)
            if not isinstance(event, dict):
                raise ValueError("replay card retention notification is not an object")
            if event.get("state") != "notification_accepted" or event.get("stimulusSequence") is None:
                continue
            key = (event.get("stimulusSequence"), event.get("emissionOrdinal"))
            if any(type(value) is not int for value in key) or key[0] <= 0 or key[1] < 0:
                raise ValueError("replay card retention notification identity is invalid")
            if key in accepted:
                raise ValueError("replay card retention has duplicate accepted notification identities")
            accepted[key] = event
        metadata.update(deliveryIntegrity="verified",
                        notificationDeliverySha256=contract["notification_delivery"]["sha256"])

    def identity(alert):
        return (alert.get("band"), alert.get("frequencyMHz"), alert.get("photoType", 0))

    previous, removed, context = Counter(), {}, {}
    for stimulus in stimuli:
        sequence = stimulus["stimulusSequence"]
        active = Counter(identity(alert) for alert in stimulus["expected"]["alerts"])
        lost = previous - active
        if lost:
            deadline = None
            notifications = stimulus.get("notifications")
            if accepted and notifications and persistence is not None:
                if len(notifications) != max(1, len(stimulus["expected"]["alerts"])) + 1:
                    raise ValueError("replay card retention has an incomplete removal bundle")
                times = []
                for ordinal, notification in enumerate(notifications):
                    event = accepted.get((sequence, ordinal))
                    payload = bytes.fromhex(notification["bytesHex"])
                    count = len(stimulus["expected"]["alerts"])
                    table_rows = max(1, count)
                    if ordinal < table_rows:
                        index = ordinal + 1 if count else 0
                        canonical = (notification.get("kind") == "alert_row" and
                            notification.get("alertRowCount") == count and notification.get("alertRowIndex") == index
                            and len(payload) == 14 and payload[:5] == bytes.fromhex("AAD8EA4308")
                            and payload[5] == (index << 4 | count))
                    else:
                        canonical = (notification.get("kind") == "display_frame" and
                                     len(payload) == 15 and payload[:5] == bytes.fromhex("AAD8EA3109"))
                    if (event is None or event.get("characteristic") != "B2CE" or
                            notification.get("channel") != "display_short" or not canonical or
                            notification.get("ordinal") != ordinal or
                            len(payload) < 7 or payload[0] != 0xAA or payload[-1] != 0xAB or
                            payload[-2] != sum(payload[:-2]) % 256 or
                            event.get("payloadHex") != notification["bytesHex"] or
                            event.get("payloadSha256") != hashlib.sha256(payload).hexdigest() or
                            type(event.get("hostMonotonicNs")) is not int or
                            event["hostMonotonicNs"] < stimulus["requestedHostMonotonicNs"] or
                            (times and event["hostMonotonicNs"] < times[-1])):
                        raise ValueError("replay card retention lacks the accepted removal bundle")
                    times.append(event["hostMonotonicNs"])
                deadline = max(times) + persistence * 1_000_000_000 + allowance_ns
            for key, count in lost.items():
                removed.setdefault(key, []).extend([deadline] * count)
        for key, count in (active - previous).items():
            # Current replay expectations omit stable row indices. Cancel only
            # as many retired instances as returned; retain the later grace
            # bounds when same-identity rows make the association ambiguous.
            if key in removed:
                possible = sorted(removed[key], key=lambda value: (value is None, value or 0))
                removed[key] = possible[count:]
                if not removed[key]:
                    del removed[key]
        context[sequence] = [deadline for instances in removed.values() for deadline in instances]
        previous = active
    return context, metadata


def verified_replay_artifact(directory, entry):
    if not isinstance(entry, dict):
        raise ValueError("replay artifact ownership is invalid")
    name, size, digest = (entry.get(key) for key in ("path", "size_bytes", "sha256"))
    if (not isinstance(name, str) or not name or Path(name).name != name or
            name in {".", ".."} or type(size) is not int or size <= 0 or
            not isinstance(digest, str) or re.fullmatch(r"[0-9a-f]{64}", digest) is None):
        raise ValueError("replay artifact ownership is invalid")
    path = directory / name
    if not path.is_file():
        raise ValueError("replay artifact disappeared")
    data = path.read_bytes()
    if len(data) != size or hashlib.sha256(data).hexdigest() != digest:
        raise ValueError("replay artifact changed")
    return data


def read_replay_contract(run, artifacts):
    """Load the exact display contract and its retained expectations."""
    if not isinstance(artifacts, dict) or "replay_display_contract" not in artifacts:
        raise ValueError("replay artifact ownership is invalid")
    entry = artifacts["replay_display_contract"]
    contract = json.loads(verified_replay_artifact(run, entry))
    if (not isinstance(contract, dict) or type(contract.get("schema_version")) is not int or
            contract["schema_version"] not in (1, 2) or
            contract.get("kind") != "bench_replay_display_contract"):
        raise ValueError("replay display contract is invalid")
    data = verified_replay_artifact(run, contract.get("expected_display_rubric"))
    return contract, [json.loads(line) for line in data.splitlines()], entry["sha256"]


def replay_runtime_source(run, window, contract):
    camera = window["camera"]
    if (contract["schema_version"] == 1 and "runtime" not in contract and
            "camera" not in contract and "capture_manifest" not in camera):
        return {"gitSha": None, "imageId": None, "bootId": None,
                "runtimeIntegrity": "legacy-unverified"}

    runtime = contract.get("runtime")
    observed = window.get("runtime_identity")
    commit = window.get("git_sha")
    if not isinstance(runtime, dict) or not isinstance(observed, dict):
        raise ValueError("replay runtime identity is missing from the display contract or window")
    boot_id, git_sha, image_id = (runtime.get(key) for key in ("boot_id", "git_sha", "image_id"))
    if (type(boot_id) is not int or not 1 <= boot_id <= 0xFFFFFFFF or
            not isinstance(git_sha, str) or not re.fullmatch(r"[0-9a-f]{7,40}", git_sha) or
            not isinstance(image_id, str) or not re.fullmatch(r"[0-9a-f]{9}", image_id) or
            not isinstance(commit, str) or not re.fullmatch(r"[0-9a-f]{7,40}", commit) or
            not commit.startswith(git_sha) or type(observed.get("boot_id")) is not int or
            any(runtime[key] != observed.get(key) for key in ("boot_id", "git_sha", "image_id"))):
        raise ValueError("replay runtime identity disagrees with the display contract")
    if contract["schema_version"] == 2:
        if len(commit) != 40 or commit != runtime.get("source_git_sha"):
            raise ValueError("replay source commit disagrees with the display contract runtime identity")
    else:
        # Version 1 binds the firmware-reported commit abbreviation only.
        commit = git_sha

    entry = window["artifacts"].get("build_upload")
    if (not isinstance(entry, dict) or
            entry.get("sha256") != runtime.get("build_upload_manifest_sha256")):
        raise ValueError("replay build artifact disagrees with the display contract")
    build = json.loads(verified_replay_artifact(run, entry))
    if not isinstance(build, dict) or build.get("expected_runtime_image_id") != image_id:
        raise ValueError("replay build artifact has a different runtime image identity")
    return {"gitSha": commit, "imageId": image_id, "bootId": boot_id,
            "runtimeIntegrity": "verified"}


def compare_run(run, limit=None, progress=None):
    window = json.loads((run / "window_result.json").read_text())
    if (window.get("result") != "COMPLETE" or
            window.get("runtime_qualification", {}).get("status") != "qualified" or
            window.get("camera", {}).get("result") != "CAPTURED" or
            window["camera"].get("video_timing_verification_result", {}).get("status") != "verified"):
        raise ValueError("replay capture is not complete and qualified")
    camera_dir = run / "camera"
    camera = window["camera"]
    contract, stimuli, contract_sha = read_replay_contract(run, window.get("artifacts"))
    source = replay_runtime_source(run, window, contract)
    camera_link = contract.get("camera")
    if "capture_manifest" in camera:
        name = camera["capture_manifest"]
        if not isinstance(name, str) or not name or Path(name).name != name or name in {".", ".."}:
            raise CameraArtifactError("camera capture manifest name is invalid")
        entry = camera_link.get("manifest") if isinstance(camera_link, dict) else None
        if not isinstance(entry, dict) or entry.get("path") != f"camera/{name}":
            raise CameraArtifactError("camera capture manifest disagrees with the display contract")
        data = verified_replay_artifact(camera_dir, {**entry, "path": name})
        manifest = json.loads(data)
        if not isinstance(manifest, dict):
            raise CameraArtifactError("camera capture manifest is not an object")
        validate_capture_manifest(manifest)
        capture = manifest.get("capture")
        timing = capture.get("video_timing_verification_result") if isinstance(capture, dict) else None
        if not isinstance(timing, dict) or timing.get("status") != "verified":
            raise CameraArtifactError("camera capture manifest does not record verified video timing")
        capture_id = manifest["capture_id"]
        if (manifest["identity"]["suite"] != "replay" or
                capture_id != camera_link.get("capture_id") or capture_id != camera.get("capture_id")):
            raise CameraArtifactError("camera capture identity does not match replay")
        verify_capture_files(camera_dir, manifest)
        video, timing_path, preflight_path = (
            resolve_manifest_artifact(camera_dir, manifest, artifact)
            for artifact in ("video", "frame_timing", "preflight")
        )
        if video is None or timing_path is None or preflight_path is None:
            raise CameraArtifactError("verified camera input disappeared")
        camera_integrity = "verified"
    else:
        # Older recordings have no declared manifest. Preserve their reading
        # path, but do not claim that their raw files passed integrity checks.
        if camera_link is not None or contract["schema_version"] == 2:
            raise CameraArtifactError("camera capture manifest declared by the display contract is missing")
        videos = list(camera_dir.glob("evidence_*.mov"))
        if len(videos) != 1:
            raise ValueError("expected exactly one recorded camera video")
        video = videos[0]
        timing_path = camera_dir / "frame_timing.ndjson"
        preflight_path = camera_dir / "camera_preflight.json"
        capture_id = None
        camera_integrity = "legacy-unverified"

    if len(stimuli) < 3:
        raise ValueError("too few replay stimuli")
    frames = [row for row in ndjson(timing_path) if row["status"] == "written"]
    host = [row["host_capture_ns"] for row in frames]
    if not frames or any(b <= a for a, b in zip(host, host[1:])):
        raise ValueError("missing or nonmonotonic camera timing")
    preflight = json.loads(preflight_path.read_text())
    if preflight.get("registration", {}).get("result") != "PASS":
        raise ValueError("camera registration did not pass")

    eligible = []
    for index in range(1, len(stimuli) - 1):
        current = expectation(stimuli[index])
        if current and current == expectation(stimuli[index - 1]) == expectation(stimuli[index + 1]):
            eligible.append(stimuli[index])
    if limit is not None:
        eligible = eligible[:limit]
    if not eligible:
        raise ValueError("no supported stable radar stimuli")
    by_sequence = {row["stimulusSequence"]: row for row in stimuli}
    retention, card_source = card_retention_context(run, contract, stimuli)

    totals = {field: {"matched": 0, "mismatched": 0, "unreadable": 0,
                      "blinkOff": 0, "notApplicable": 0} for field in
              ("frequency", "band", "direction", "counter")}
    cards = {"matched": 0, "mismatched": 0, "unreadable": 0, "notApplicable": 0}
    completeness = {"matched": 0, "mismatched": 0, "unreadable": 0,
                    "deferredWithinPersistence": 0, "notApplicable": 0}
    exceptions = []
    for checked, stimulus in enumerate(eligible, 1):
        requested = stimulus["requestedHostMonotonicNs"] + 180_000_000
        index = bisect.bisect_left(host, requested)
        index = min(max(index, 1), len(frames) - 1)
        row = frames[index]
        if abs(row["host_capture_ns"] - requested) > 20_000_000:
            raise ValueError("camera timing has no nearby frame")
        when = (row["video_pts_value"] / row["video_pts_timescale"] +
                (requested - row["host_capture_ns"]) / 1e9)
        video_time, rgb = frame_at(video, when)
        observed = read_pixels(registered_pixels(rgb, preflight["registration"]))
        expected = expectation(stimulus)
        for field in totals:
            if expected[field] is None:
                totals[field]["notApplicable"] += 1
                continue
            blink_off = ((field == "band" and stimulus["expected"]["bandBlink"]) or
                         (field == "direction" and stimulus["expected"]["arrowBlink"]))
            category = ("blinkOff" if observed[field] is None and blink_off else
                        "unreadable" if observed[field] is None else
                        "matched" if observed[field] == expected[field] else "mismatched")
            totals[field][category] += 1
            if category in ("mismatched", "unreadable") and len(exceptions) < 30:
                exceptions.append({"sequence": stimulus["stimulusSequence"], "videoSeconds": round(video_time, 3),
                                   "field": field, "expected": expected[field], "observed": observed[field],
                                   "category": category})
        sequence = stimulus["stimulusSequence"]
        expected_cards = secondary_identities(stimulus)
        neighbors = (by_sequence.get(sequence - 1), by_sequence.get(sequence + 1))
        if None in neighbors or any(
            secondary_identities(neighbor) != expected_cards for neighbor in neighbors
        ):
            cards["notApplicable"] += 1
            completeness["notApplicable"] += 1
        else:
            visible = [(frequency, direction) for present, frequency, direction in observed["cards"] if present]
            needed = Counter(expected_cards)
            seen = Counter(identity for identity in visible if None not in identity)
            if not expected_cards:
                category = "notApplicable"
            elif all(seen[value] >= count for value, count in needed.items()):
                category = "matched"
            elif any(None in identity for identity in visible):
                category = "unreadable"
            else:
                category = "mismatched"
            cards[category] += 1
            if category not in ("matched", "notApplicable") and len(exceptions) < 30:
                exceptions.append({"sequence": sequence, "videoSeconds": round(video_time, 3),
                                   "field": "secondaryCardTextDirection", "expected": expected_cards,
                                   "observed": visible, "category": category})
            deadlines = retention[sequence]
            unsupported = any(not alert["priority"] and (
                alert["band"] not in ("k", "ka", "x", "ku") or
                (alert.get("photoType") and
                 PHOTO_LABELS.get(alert["photoType"], f'P{alert["photoType"]}') not in PHOTO_CANDIDATES))
                for alert in stimulus["expected"]["alerts"])
            if unsupported:
                complete_category = "unreadable"
                reason = "a live secondary identity is outside the pixel reader's supported scope"
            elif any(deadline is None for deadline in deadlines):
                complete_category = "unreadable"
                reason = "removed alerts lack bound configuration or accepted removal timing"
            elif any(row["host_capture_ns"] <= deadline for deadline in deadlines):
                complete_category = "deferredWithinPersistence"
                reason = "a removed alert may lawfully remain as a gray card"
            elif len(visible) != len(expected_cards):
                complete_category, reason = "mismatched", "occupied card count differs after retention grace"
            elif any(None in identity for identity in visible):
                complete_category, reason = "unreadable", "occupied card identity is unreadable"
            else:
                complete_category = "matched" if seen == needed else "mismatched"
                reason = "complete visible card multiset compared after retention grace"
            completeness[complete_category] += 1
            if complete_category in ("mismatched", "unreadable") and len(exceptions) < 30:
                exceptions.append({"sequence": sequence, "videoSeconds": round(video_time, 3),
                                   "field": "secondaryCardCompleteness", "expected": expected_cards,
                                   "observed": visible, "occupiedCount": len(visible),
                                   "cardActivityPixels": observed["cardActivityPixels"],
                                   "category": complete_category, "reason": reason})
        if progress is not None and (checked % 100 == 0 or checked == len(eligible)):
            progress(checked, len(eligible))
    return {"result": ("FAIL" if any(v["mismatched"] for v in totals.values()) else
                       "FAIL" if cards["mismatched"] else
                       "FAIL" if completeness["mismatched"] else
                       "INCONCLUSIVE" if cards["unreadable"] or any(v["unreadable"] for v in totals.values()) or
                       completeness["unreadable"] or
                       any(not v["matched"] for v in totals.values()) else "PASS"),
            "scope": "registered 1280x720 view; unmuted, stable K/Ka/X radar states; one camera frame per replay step; blink-off arrows and bands are permitted",
            "source": {**source, "cameraCaptureId": capture_id,
                       "cameraIntegrity": camera_integrity,
                       "displayContractSha256": contract_sha, "cardRetention": card_source},
            "framesChecked": len(eligible), "fields": totals, "secondaryCardTextDirection": cards,
            "secondaryCardCompleteness": completeness,
            "exceptions": exceptions}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path, help="replay artifact directory")
    parser.add_argument("--limit", type=int, help="analyze the first N eligible stimuli while developing")
    parser.add_argument("--output", type=Path, help="write a separate post-capture JSON report")
    parser.add_argument("--progress", action="store_true", help="report post-capture decoding progress")
    args = parser.parse_args()
    try:
        if not shutil.which("ffmpeg"):
            raise ValueError("ffmpeg is required")
        progress = (lambda checked, total: print(
            f"[bench] visual fields {checked}/{total} sampled frames", file=sys.stderr, flush=True
        )) if args.progress else None
        report = compare_run(args.run, args.limit, progress)
    except (CameraArtifactError, OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        report = {"result": "INCONCLUSIVE", "reason": str(error)}
    rendered = json.dumps(report, indent=2) + "\n"
    if args.output is None:
        print(rendered, end="")
    else:
        temporary = args.output.with_name(args.output.name + ".tmp")
        temporary.write_text(rendered)
        temporary.replace(args.output)
    raise SystemExit({"PASS": 0, "FAIL": 1, "INCONCLUSIVE": 2}[report["result"]])


if __name__ == "__main__":
    main()
