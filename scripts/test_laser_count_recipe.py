#!/usr/bin/env python3
"""Host-only acquisition checks for the actual V1 priority-laser/count case."""
from copy import deepcopy
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest

import numpy as np
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts/bench"), str(ROOT / "scripts")]
import behavior_audio_runner as runner
import behavior_bench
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
        self.assertEqual(behavior_bench.required_checks("laser-count"), set(recipe.LABELS))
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
        args = SimpleNamespace(suite="laser-count", laser_mixed_only=True)
        labels = tuple(case["label"] for case in recipe.laser_cases(17, mixed_only=True))
        self.assertEqual(labels, ("radar_before", "laser_pair_enabled", "radar_after"))
        self.assertEqual(behavior_bench.selected_required_checks(args), set(labels))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "observations.json").write_text(json.dumps({"laser_mixed_only": True, "audio": []}))
            rows = recipe.analyze_laser_count(root)
            self.assertEqual([row["check"] for row in rows], list(labels))
            self.assertTrue(all(row["result"] == "INCOMPLETE" for row in rows))
        args.laser_mixed_only = False
        self.assertEqual(behavior_bench.selected_required_checks(args), set(recipe.LABELS))

    def test_full_accepted_pair_tables_and_both_real_display_planes(self):
        authored, resolved, events = pair_capture(recipe.laser_cases(50)[2])
        recipe.verify_laser_delivery(authored, resolved, events)
        for event_index, change in ((48, "AAD8EA430800000000000000"), (49, "AAD8EA31095B5BFF21810C0440"),
                                    (30, "AAD8EA4308115E5600B38400")):
            altered = deepcopy(events)
            altered[event_index]["payloadHex"] = framed(change)
            with self.assertRaises(recipe.Incomplete):
                recipe.verify_laser_delivery(authored, resolved, altered)

    def test_acoustic_results_use_the_two_native_windows_and_live_radar_witness(self):
        # The separate delivery tests exercise the native packet validator. Here
        # its admitted microphone bounds drive the real four-word/count recognizer.
        rate = recipe.SAMPLE_RATE
        failed_prefix = False
        old_build = True
        level = 15
        ns = 10**9
        identity = {"git": "1234567", "image": "a" * 9}
        firmware = {**identity, "elf_sha256": "a"*64, "application_sha256": "b"*64}
        microphone = "fixture"
        plan = {"suite": "laser-count", "audio_case_set": "laser-count", "laser_count_firmware": firmware,
                "identity": identity, "microphone": microphone, "audio_level_policy": "saved_capped_at_50",
                "audio": [{"label": name} for name in recipe.LABELS]}
        def validate(_directory, _item, case, _identity):
            name = case["label"]
            mixed = name.startswith("laser_pair")
            samples = np.random.default_rng(1).normal(0, .00005, 20 * rate)
            def speak(key, second):
                clips, _ = recipe.reference_clips(recipe.ASSETS, key)
                words = np.concatenate(clips).astype(float) / 32768
                offset = round(second * rate)
                samples[offset:offset+len(words)] += .2 * words
            phases = [{"phase": "external_1", "first_stimulus_sequence": 13, "request_start_ns": 8*ns}]
            if mixed:
                phases.insert(0, {"phase": "external_0", "first_stimulus_sequence": 1, "request_start_ns": 4*ns})
                if not failed_prefix:
                    speak("k_behind", 4.3)
            phrase = "laser_short" if old_build and name == "laser_pair_enabled" else case["phrase"]
            speak(phrase, 8.3)
            proof = {"microphone_device": microphone, "normal_before": {"boot": recipe.LABELS.index(name)+1},
                     "audio_origin_bounds_ns": [0, 0], "artifacts": {"microphone/microphone.wav": "1"*64},
                     "tail": {"clear_accepted_ns": 17*ns, "observed_until_ns": 19*ns}}
            return proof, samples, None, {"phase_intervals": phases}
        def read(path):
            if path.name == "observations.json":
                return plan
            if path.name == "behavior_replay_result.json":
                return {"events": [dict(state="notification_accepted", stimulusSequence=seq, hostMonotonicNs=t*ns)
                                   for seq,t in ((1,4),(13,8))]}
            return {"device_uid":"fixture-uid"}
        journal = SimpleNamespace(value={"baseline":{"backup":{"voiceVolume":level}}})
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(recipe.RecoveryJournal,"load",return_value=journal), \
                mock.patch.object(runner,"validate_phase",side_effect=validate), mock.patch.object(runner,"load_json",side_effect=read):
            directory = Path(tmp)
            for old_build, failed_prefix, verdict in ((True,False,"FAIL"), (False,False,"PASS"), (True,True,"INCOMPLETE")):
                with self.subTest(old_build=old_build,failed_prefix=failed_prefix):
                    rows = {r["check"]: r for r in recipe.analyze_laser_count(directory)}
                    self.assertEqual(rows["laser_pair_enabled"]["result"], verdict, rows["laser_pair_enabled"]["incomplete"])
                    self.assertEqual(rows["laser_pair_enabled"]["observation_s"], [8,19])
                    self.assertEqual(rows["laser_pair_disabled"]["radar_witness"]["observation_s"], [4,8])
                    self.assertEqual(rows["radar_before"]["result"],"PASS")
                    self.assertEqual(rows["radar_after"]["result"],"PASS")
                    self.assertEqual(rows["laser_single"]["result"],"PASS")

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

    def test_partial_acquisition_keeps_all_five_paths_and_no_product_failure(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            rows = recipe.analyze_laser_count(base)
            self.assertEqual([row["check"] for row in rows], list(recipe.LABELS))
            self.assertTrue(all(row["result"] == "INCOMPLETE" and not row["observed_words"] for row in rows))
            self.assertEqual(json.loads((base / "laser-count-result.json").read_text())["result"], "INCOMPLETE")

    def test_reference_that_starts_after_terminal_clear_cannot_qualify_absence(self):
        row = {"result": "PASS", "start_s": 1.5, "audio_origin_bounds_ns": [100, 101],
               "cue_clear_host_ns": 1_500_000_100}
        recipe.admitted_onset(row)
        self.assertEqual(row["result"], "INCOMPLETE")


if __name__ == "__main__":
    unittest.main()
