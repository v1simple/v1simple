"""Physical laser/count encounters."""
from __future__ import annotations

import hashlib
from pathlib import Path

from behavior_capture import terminal_clear_bundle
from behavior_state import Incomplete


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
