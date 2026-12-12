#!/usr/bin/env python3
"""Host-only acquisition checks for the actual V1 priority-laser/count case."""
from copy import deepcopy
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest

from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts/bench"), str(ROOT / "scripts")]
import behavior_audio_runner as runner
import laser_count_recipe as recipe


def framed(prefix):
    raw = bytes.fromhex(prefix)
    return (raw + bytes([sum(raw) % 256, 0xAB])).hex()


def pair_capture(case):
    target = recipe.laser_input(case)
    resolved = []
    events = []
    for i, sample in enumerate(target["samples"]):
        rows = [{**r, "bandMask": {"laser": 1, "k": 4}[r["band"]],
                 "directionMask": 0x20 if r["direction"] == "FRONT" else 0x80,
                 "junk": False} for r in sample["alerts"]]
        resolved.append({**sample, "muted": False, "alerts": rows,
                         "phase": "external_" + str(sample["phaseIndex"]), "laserDisplayOnly": True})
        # The same unbroken one-row radar table appears on both sides of the laser display edge.
        packets = ["AAD8EA4308115E5600B38480",
                   "AAD8EA310906063F84840C0440" if i < 12 else "AAD8EA31095B5BFF21210C0440"]
        for ordinal, value in enumerate(packets):
            events.append(dict(state="notification_accepted", stimulusSequence=i+1, emissionOrdinal=ordinal,
                               payloadHex=framed(value)))
    return target, {"samples": resolved}, events


class LaserCountTests(unittest.TestCase):
    def test_single_pair_muted_count_and_radar_controls(self):
        cases = recipe.laser_cases(17)
        for case in cases:
            settings = runner.audio_patch(case)
            self.assertEqual(settings["voiceVolume"], 17)
            self.assertEqual(settings["voiceAlertMode"], 1)
            self.assertTrue(settings["voiceDirectionEnabled"])
            self.assertFalse(settings["announceSecondaryAlerts"])
            self.assertEqual(settings["announceBogeyCount"], case["label"] != "laser_pair_disabled")
        inputs = [runner.authored_input(c) for c in cases]
        self.assertEqual(inputs[0], inputs[4])
        self.assertEqual(inputs[2], inputs[3])
        self.assertEqual(len(inputs[1]["samples"][0]["alerts"]), 1)
        self.assertEqual([r["band"] for r in inputs[0]["samples"][0]["alerts"]], ["k", "ka"])
        self.assertEqual(len(inputs[2]["samples"]), 40)

    def test_mixed_release_case_requires_both_controls_and_keeps_the_full_comparison(self):
        labels = tuple(case["label"] for case in recipe.laser_cases(17, mixed_only=True))
        self.assertEqual(labels, ("radar_before", "laser_pair_enabled", "radar_after"))

    def test_full_accepted_pair_tables_and_both_real_display_planes(self):
        authored, resolved, events = pair_capture(recipe.laser_cases(50)[2])
        recipe.verify_laser_delivery(authored, resolved, events)
        for event_index, change in ((48, "AAD8EA430800000000000000"), (49, "AAD8EA31095B5BFF21810C0440"),
                                    (30, "AAD8EA4308115E5600B38400")):
            altered = deepcopy(events)
            altered[event_index]["payloadHex"] = framed(change)
            with self.assertRaises(recipe.Incomplete):
                recipe.verify_laser_delivery(authored, resolved, altered)

    def test_changed_or_ambiguous_firmware_rejected(self):
        image = bytearray(512)
        image[0] = 0xe9
        image[32:36] = bytes.fromhex("3254cdab")
        image[176:208] = bytes(range(32))
        image[224:231] = b"1234567"
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "app.bin"
            path.write_bytes(image)
            receipt = recipe.image_identity(path, "1234567", image[176:208].hex()[:9])
            self.assertEqual(receipt["elf_sha256"], bytes(range(32)).hex())
            for git, descriptor in (("f" * 7, receipt["image"]), ("1234567", "f" * 9)):
                with self.assertRaises(recipe.Incomplete):
                    recipe.image_identity(path, git, descriptor)

    def test_no_patch_if_current_volume_drops_below_pinned_level(self):
        dev = SimpleNamespace(mode=mock.Mock(), journal=mock.Mock(), http=mock.Mock())
        dev.http.request.return_value = {"voiceVolume": 12}
        with self.assertRaisesRegex(recipe.Incomplete, "increase"):
            runner.configure(dev, recipe.laser_cases(13)[1])
        dev.journal.audio_intent.assert_not_called()
        dev.http.request.assert_called_once_with("/api/audio/settings")
