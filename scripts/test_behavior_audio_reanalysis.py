#!/usr/bin/env python3
"""Offline CLI controls through the shared audio admission and grading path.

Camera decoding and phrase recognition have their own independent oracle tests.
These controls retain real case receipts, accepted replay bytes, native sample
continuity, acoustic timing, silence grading and separate report destinations.
"""
from contextlib import ExitStack, redirect_stderr, redirect_stdout
from copy import deepcopy
import hashlib
import io
import json
from pathlib import Path
import runpy
import sys
import tempfile
import unittest
from unittest import mock
import wave

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "scripts/bench"))
import behavior_bench as bench
import behavior_audio_runner as audio
import behavior_encounter as encounter
import test_read_replay_fields as reader_fixtures
from test_behavior_audio_runner import fixture, reseal, save


def file_hashes(directory):
    return {str(path.relative_to(directory)): hashlib.sha256(path.read_bytes()).hexdigest()
            for path in directory.rglob("*") if path.is_file()}


def microphone_samples(base, proof, item, *, tone_offset=None):
    """Nonflat one-LSB PCM, with an optional exact 20 ms portable control."""
    rate = audio.SAMPLE_RATE
    samples = np.resize(np.array([1, -1], dtype=np.int16), 25 * rate)
    if tone_offset is not None:
        tone = np.round(.035 * 32768 * np.sin(2 * np.pi * 1000 * np.arange(441) / rate)).astype(np.int16)
        samples[tone_offset:tone_offset + len(tone)] += tone
    path = base / "microphone/microphone.wav"
    with wave.open(str(path), "wb") as stream:
        stream.setnchannels(1)
        stream.setsampwidth(2)
        stream.setframerate(rate)
        stream.writeframes(samples.astype("<i2").tobytes())
    capture = json.loads((base / "microphone/capture.json").read_text())
    capture["wav_sha256"] = audio.file_sha(path)
    save(base / "microphone/capture.json", capture)
    reseal(base, proof, item)


class OfflineAudioCliTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name).resolve()

    def capture(self, recipe="k-volume", *, legacy=False, tone_offset=None):
        directory = self.directory / "capture"
        directory.mkdir()
        items = []
        for number, case in enumerate(audio.CASE_SETS[recipe]):
            base, proof, item, identity = fixture(directory, case, number)
            microphone_samples(base, proof, item)
            if tone_offset is not None and case["label"] == "detector_zero":
                admitted, samples, _, delivery = audio.validate_phase(directory, item, case, identity)
                first, _ = audio.acoustic_observation(admitted, samples, delivery)
                microphone_samples(base, proof, item, tone_offset=first + tone_offset)
            # Existing derived files and original qualification must stay
            # inspectable byte for byte after the public analysis command.
            save(base / "pixels.json", {"original": "camera analysis"})
            save(base / "delivery.json", {"original": "transport analysis"})
            items.append(item)
        plan = {"schema": 1, "suite": "audio" if legacy else recipe,
                "capture_completed": True, "audio": items, "identity": identity}
        if not legacy:
            plan["audio_case_set"] = recipe
        save(directory / "observations.json", plan)
        save(directory / "audio-result.json", {"original": "acoustic analysis"})
        save(directory / "result.json", {"result": "FAIL", "restoration": "verified",
                                          "original": "qualification remains authoritative"})
        (directory / ".runner.lock").touch()
        return directory

    def reanalyze(self, directory, output, *, speech_mute=False):
        with ExitStack() as stack:
            # Substitute camera observations, keeping actual source admission,
            # shared grading, report writing and the CLI dispatch in the path.
            camera = stack.enter_context(mock.patch.object(audio, "RecordedFrames"))
            stack.enter_context(mock.patch.object(audio, "visual_case", return_value=(
                {"result": "PASS"}, {"camera_boundary_fixture": True, "idle": []})))
            stack.enter_context(mock.patch("behavior_encounter.encounter_onset", return_value={"result": "PASS"}))
            stack.enter_context(mock.patch("behavior_encounter.encounter_clear", side_effect=lambda _frames, proof,
                _delivery, **_kwargs: {"result": "PASS", "host_clear_bounds_ns": [
                    proof["tail"]["clear_accepted_ns"] + 50_000_000,
                    proof["tail"]["clear_accepted_ns"] + 55_000_000]}))
            stack.enter_context(mock.patch("behavior_encounter.speech_live", return_value={"result": "PASS"}))
            recognizer = stack.enter_context(mock.patch.object(audio, "phrase_observation", return_value={
                "result": "PASS", "start_s": 7.5, "duration_s": 2,
                "baseline_rms": .0001, "signal_rms": .05}))
            analyzer = stack.enter_context(mock.patch.object(audio, "analyze_audio_cases", wraps=audio.analyze_audio_cases))
            lease = stack.enter_context(mock.patch.object(bench, "DutLease"))
            runner = stack.enter_context(mock.patch.object(bench, "Runner"))
            stack.enter_context(redirect_stderr(io.StringIO()))
            stack.enter_context(redirect_stdout(io.StringIO()))
            args = ["analyze", "--out-dir", str(directory), "--analysis-dir", str(output)]
            if speech_mute:
                args.append("--regrade-detector-mute")
            code = bench.main(args)
        lease.assert_not_called()
        runner.assert_not_called()
        analyzer.assert_called_once_with(directory, output_directory=output, regrade_detector_mute=speech_mute)
        return code, json.loads((output / "audio-result.json").read_text()), camera, recognizer

    def test_normal_cli_selects_each_shared_recipe_without_rewriting_originals(self):
        for recipe in ("audio", "k-volume"):
            with self.subTest(recipe=recipe), tempfile.TemporaryDirectory() as temporary:
                self.directory = Path(temporary).resolve()
                source = self.capture(recipe)
                original = file_hashes(source)
                output = self.directory / "reanalysis"
                code, report, camera, recognizer = self.reanalyze(source, output)
                self.assertEqual(code, 0, report)
                self.assertEqual(report["case_set"], recipe)
                self.assertEqual({row["check"] for row in report["checks"]}, set(audio.audio_check_names(recipe)))
                self.assertEqual(len(report["checks"]), len(audio.audio_check_names(recipe)))
                self.assertEqual(set(report["phases"]), {case["label"] for case in audio.CASE_SETS[recipe]})
                self.assertEqual(report["source_identity"]["git"], "1234567")
                self.assertEqual(report["restoration"]["recorded_status"], "verified")
                self.assertFalse(report["qualification_replaced"])
                self.assertEqual(file_hashes(source), original)
                for case in audio.CASE_SETS[recipe]:
                    self.assertTrue((output / f'audio-{case["label"]}/delivery.json').is_file())
                    self.assertTrue((output / f'audio-{case["label"]}/onset.json').is_file())
                self.assertEqual(recognizer.call_count, 3 if recipe == "audio" else 2)
                camera.assert_called_once_with(source / "camera")

    def test_new_capture_and_explicit_regrade_select_the_speech_criterion(self):
        source = self.capture("audio", tone_offset=100)
        original = file_hashes(source)
        _, report, _, _ = self.reanalyze(source, self.directory / "speech-regrade", speech_mute=True)
        rows = {row["check"]: row for row in report["checks"]}
        self.assertEqual(rows["audio_detector_zero"]["criterion"], audio.DETECTOR_MUTE_CRITERION)
        self.assertNotIn("criterion", rows["audio_speaker_zero"])
        self.assertEqual(file_hashes(source), original)

        observations = source / "observations.json"
        plan = json.loads(observations.read_text())
        plan["detector_mute_criterion"] = audio.DETECTOR_MUTE_CRITERION
        save(observations, plan)
        _, report, _, _ = self.reanalyze(source, self.directory / "marked")
        rows = {row["check"]: row for row in report["checks"]}
        self.assertEqual(rows["audio_detector_zero"]["criterion"], audio.DETECTOR_MUTE_CRITERION)
        self.assertNotIn("criterion", rows["audio_speaker_zero"])

    def test_legacy_k_capture_inventory_selects_the_supported_recipe(self):
        source = self.capture(legacy=True)
        original = file_hashes(source)
        code, report, _, _ = self.reanalyze(source, self.directory / "derived")
        self.assertEqual(code, 0, report)
        self.assertEqual(report["case_set"], "k-volume")
        self.assertEqual(file_hashes(source), original)

    def test_unknown_recipe_or_changed_case_cannot_receive_a_pass(self):
        for changed in ("unknown recipe", "changed case"):
            with self.subTest(changed=changed), tempfile.TemporaryDirectory() as temporary:
                self.directory = Path(temporary).resolve()
                source = self.capture()
                plan = json.loads((source / "observations.json").read_text())
                if changed == "unknown recipe":
                    plan["audio_case_set"] = "unregistered-recipe"
                else:
                    base = source / "audio-before"
                    proof = json.loads((base / "phase.json").read_text())
                    proof["case"]["frequency"] += 1
                    reseal(base, proof, plan["audio"][0])
                save(source / "observations.json", plan)
                original = file_hashes(source)
                code, report, _, _ = self.reanalyze(source, self.directory / "derived")
                self.assertEqual(code, 2, report)
                self.assertTrue(all(row["result"] == "INCOMPLETE" for row in report["checks"]), report)
                self.assertEqual(file_hashes(source), original)

    def test_malformed_case_inventory_is_incomplete_instead_of_an_exception(self):
        for inventory in (None, [None], ["not a case object"]):
            with self.subTest(inventory=inventory), tempfile.TemporaryDirectory() as temporary:
                self.directory = Path(temporary).resolve()
                source = self.capture()
                plan = json.loads((source / "observations.json").read_text())
                plan["audio"] = inventory
                save(source / "observations.json", plan)
                original = file_hashes(source)
                code, report, _, _ = self.reanalyze(source, self.directory / "derived")
                self.assertEqual(code, 2, report)
                self.assertTrue(all(row["result"] == "INCOMPLETE" for row in report["checks"]))
                self.assertEqual(file_hashes(source), original)

    def test_nonobject_plan_exits_the_actual_cli_as_incomplete(self):
        source = self.capture()
        for value in ([], None, "not an observations object"):
            with self.subTest(value=value):
                save(source / "observations.json", value)
                original = file_hashes(source)
                argv = ["behavior_bench.py", "analyze", "--out-dir", str(source),
                        "--analysis-dir", str(self.directory / "derived")]
                with mock.patch.object(sys, "argv", argv), redirect_stdout(io.StringIO()), \
                        redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as outcome:
                    runpy.run_path(str(ROOT / "scripts/behavior_bench.py"), run_name="__main__")
                self.assertEqual(outcome.exception.code, 2)
                self.assertEqual(file_hashes(source), original)

    def test_malformed_nested_phase_metadata_is_incomplete(self):
        for corruption in ("target provenance", "configured state"):
            with self.subTest(corruption=corruption), tempfile.TemporaryDirectory() as temporary:
                self.directory = Path(temporary).resolve()
                source = self.capture()
                plan = json.loads((source / "observations.json").read_text())
                base = source / "audio-before"
                proof = json.loads((base / "phase.json").read_text())
                if corruption == "target provenance":
                    proof["target_capture"]["provenance"] = None
                else:
                    proof["configured"] = proof["retained"] = None
                reseal(base, proof, plan["audio"][0])
                save(source / "observations.json", plan)
                original = file_hashes(source)
                code, report, _, _ = self.reanalyze(source, self.directory / "derived")
                self.assertEqual(code, 2, report)
                self.assertTrue(all(row["result"] == "INCOMPLETE" for row in report["checks"]))
                self.assertEqual(file_hashes(source), original)

    def test_unusable_restoration_receipt_keeps_checks_without_claiming_a_complete_pass(self):
        for corruption in ("missing", "malformed JSON", "nonobject JSON"):
            with self.subTest(corruption=corruption), tempfile.TemporaryDirectory() as temporary:
                self.directory = Path(temporary).resolve()
                source = self.capture()
                receipt = source / "result.json"
                if corruption == "missing":
                    receipt.unlink()
                elif corruption == "malformed JSON":
                    receipt.write_text("{")
                else:
                    save(receipt, [])
                original = file_hashes(source)
                code, report, _, _ = self.reanalyze(source, self.directory / "derived")
                self.assertEqual(code, 2, report)
                self.assertEqual(report["result"], "INCOMPLETE")
                self.assertTrue(all(row["result"] == "PASS" for row in report["checks"]))
                self.assertNotEqual(report["restoration"].get("recorded_status"), "verified")
                self.assertFalse(report["qualification_replaced"])
                self.assertEqual(file_hashes(source), original)

    def test_declared_equipment_return_requires_matching_behavior_and_return_bytes(self):
        for condition in ("valid", "changed behavior binding", "changed return", "missing return"):
            with self.subTest(condition=condition), tempfile.TemporaryDirectory() as temporary:
                self.directory = Path(temporary).resolve()
                source = self.capture()
                returned = self.directory / "board/returned.json"
                save(returned, {"result": "PASS", "configuration_restored": True})
                parent = {"behavior": {"path": "capture/result.json",
                                      "sha256": audio.file_sha(source / "result.json")},
                          "original_return": {"path": "board/returned.json", "sha256": audio.file_sha(returned)}}
                if condition == "changed behavior binding":
                    parent["behavior"]["sha256"] = "0" * 64
                save(self.directory / "result.json", parent)
                parent_bytes = (self.directory / "result.json").read_bytes()
                if condition == "changed return":
                    save(returned, {"result": "INCOMPLETE", "configuration_restored": False})
                elif condition == "missing return":
                    returned.unlink()
                original = file_hashes(source)
                code, report, _, _ = self.reanalyze(source, self.directory / "derived")
                self.assertEqual(code, 0 if condition == "valid" else 2, report)
                self.assertEqual(report["result"], "PASS" if condition == "valid" else "INCOMPLETE")
                self.assertTrue(all(row["result"] == "PASS" for row in report["checks"]))
                if condition == "valid":
                    self.assertTrue(report["equipment_return"]["recorded"]["configuration_restored"])
                else:
                    self.assertEqual(report["equipment_return"]["result"], "INCOMPLETE")
                self.assertEqual(file_hashes(source), original)
                self.assertEqual((self.directory / "result.json").read_bytes(), parent_bytes)

    def test_missing_camera_evidence_remains_incomplete(self):
        source = self.capture()
        original = file_hashes(source)
        output = self.directory / "derived"
        with mock.patch.object(audio, "RecordedFrames", side_effect=audio.CaptureError("missing source exposures")), \
                redirect_stderr(io.StringIO()), redirect_stdout(io.StringIO()):
            code = bench.main(["analyze", "--out-dir", str(source), "--analysis-dir", str(output)])
        report = json.loads((output / "audio-result.json").read_text())
        self.assertEqual(code, 2)
        self.assertTrue(all(row["result"] == "INCOMPLETE" for row in report["checks"]))
        self.assertTrue(all("missing source exposures" in row["onset"]["reason"]
                            for row in report["checks"] if row["check"].endswith("_visual")))
        self.assertEqual(file_hashes(source), original)

    def test_missing_camera_cannot_erase_a_verified_acoustic_failure(self):
        source = self.capture()
        original = file_hashes(source)
        output = self.directory / "derived"
        with mock.patch.object(audio, "RecordedFrames", side_effect=audio.CaptureError("missing source exposures")), \
                mock.patch.object(audio, "phrase_observation", return_value={
                    "result": "FAIL", "failures": ["a different spoken word was identified"],
                    "start_s": 7.5, "duration_s": 2}), \
                redirect_stderr(io.StringIO()), redirect_stdout(io.StringIO()):
            code = bench.main(["analyze", "--out-dir", str(source), "--analysis-dir", str(output)])
        report = json.loads((output / "audio-result.json").read_text())
        checks = {row["check"]: row for row in report["checks"]}
        self.assertEqual(code, 1, report)
        for name in ("before", "recovery"):
            self.assertEqual(checks[f"audio_{name}"]["result"], "FAIL")
            self.assertEqual(checks[f"audio_{name}"]["phrase_identity"]["result"], "FAIL")
            self.assertEqual(checks[f"audio_{name}_visual"]["result"], "INCOMPLETE")
        self.assertEqual(checks["audio_detector_zero"]["result"], "INCOMPLETE")
        self.assertEqual(file_hashes(source), original)

    def test_analysis_destination_cannot_be_the_capture_or_a_child(self):
        source = self.capture()
        original = file_hashes(source)
        for target in (source, source / "replacement"):
            with self.subTest(target=target), mock.patch.object(audio, "analyze_audio_cases") as analyze:
                with self.assertRaisesRegex(bench.Incomplete, "separate"):
                    bench.main(["analyze", "--out-dir", str(source), "--analysis-dir", str(target)])
                analyze.assert_not_called()
        self.assertEqual(file_hashes(source), original)

    def test_normal_cli_silence_grade_catches_the_same_burst_at_both_offsets(self):
        for offset, expected in ((None, "PASS"), (11350, "FAIL"), (11902, "FAIL")):
            with self.subTest(offset=offset), tempfile.TemporaryDirectory() as temporary:
                self.directory = Path(temporary).resolve()
                source = self.capture(tone_offset=offset)
                original = file_hashes(source)
                code, report, _, _ = self.reanalyze(source, self.directory / "derived")
                checks = {row["check"]: row for row in report["checks"]}
                self.assertEqual(code, 0 if expected == "PASS" else 1, report)
                silent = checks["audio_detector_zero"]
                self.assertEqual(silent["result"], expected)
                self.assertEqual(len(silent["significant_sound_events"]), 0 if offset is None else 1)
                self.assertEqual(checks["audio_detector_zero_visual"]["result"], "PASS")
                self.assertEqual(checks["audio_before"]["result"], "PASS")
                self.assertEqual(checks["audio_recovery"]["result"], "PASS")
                self.assertEqual(file_hashes(source), original)


class LivePhraseTimingTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name).resolve()
        case = deepcopy(audio.K_VOLUME_CASES[0])
        _, _, item, identity = fixture(self.directory, case)
        self.proof, self.samples, self.clips, self.delivery = audio.validate_phase(self.directory, item, case, identity)

    def test_shifted_known_phrase_keeps_identity_but_fails_live_onset(self):
        normal = np.random.default_rng(71).normal(0, .00005, len(self.samples))
        phrase = .3 * np.concatenate(self.clips).astype(np.float64) / 32768
        start = round(7.5 * audio.SAMPLE_RATE)
        normal[start:start + len(phrase)] += phrase
        first, last = audio.acoustic_observation(self.proof, normal, self.delivery)
        shifted = normal.copy()
        shifted[first:last] = np.roll(shifted[first:last], 10 * audio.SAMPLE_RATE)
        before = audio.audible_case(self.proof, normal, self.clips, self.delivery)
        after = audio.audible_case(self.proof, shifted, self.clips, self.delivery)
        self.assertEqual(before["result"], "PASS", before)
        self.assertEqual(after["phrase_identity"]["result"], "PASS", after)
        self.assertEqual(after["timely_onset"]["result"], "FAIL", after)
        self.assertEqual(after["phrase_completion"]["result"], "PASS", after)
        self.assertEqual(after["result"], "FAIL", after)
        self.assertGreater(after["host_onset_bounds_ns"][0], self.proof["tail"]["clear_accepted_ns"])
        self.assertEqual(after["timely_onset"]["end_event"], "microphone matched first word begins")
        self.assertEqual(after["phrase_completion"]["end_event"], "microphone matched final word ends")

    def test_only_later_foreign_sound_preserves_timing_and_never_qualifies_silence(self):
        rate = audio.SAMPLE_RATE
        phrase = .3 * np.concatenate(self.clips).astype(np.float64) / 32768
        tone = .05 * np.sin(2 * np.pi * 1000 * np.arange(rate // 3) / rate)
        first = round(9.5 * rate)
        for location, signal, timed in ((18, tone, True), (7.5, tone, False), (18, phrase, False)):
            with self.subTest(location=location, duplicate=signal is phrase):
                pcm = np.random.default_rng(47).normal(0, .00005, len(self.samples))
                pcm[first:first + len(phrase)] += phrase
                other = round(location * rate)
                pcm[other:other + len(signal)] += signal
                result = audio.audible_case(self.proof, pcm, self.clips, self.delivery)
                self.assertNotEqual(result["result"], "PASS")
                self.assertEqual("host_onset_bounds_ns" in result, timed)
                self.assertEqual(result["phrase_identity"]["result"] == "PASS", timed)
                if timed:
                    self.assertEqual(result["result"], "INCOMPLETE")
                    self.assertEqual(result["timely_onset"]["result"], "PASS")
                    self.assertEqual(result["phrase_completion"]["result"], "PASS")
                    self.assertEqual(audio.silent_case(self.proof, pcm, self.delivery,
                                                      [result, result])["result"], "INCOMPLETE")

    def test_voice_only_tail_distinguishes_tone_duplicate_and_partial_speech(self):
        rate = audio.SAMPLE_RATE
        phrase = .3 * np.concatenate(self.clips).astype(np.float64) / 32768
        prefix = phrase[:sum(len(word) for word in self.clips[:2])]
        band_word = phrase[:len(self.clips[0])]
        tone = .05 * np.sin(2 * np.pi * 3124 * np.arange(rate // 3) / rate)
        proof = dict(self.proof, post_phrase_policy=audio.POST_PHRASE_POLICY)
        for sound, expected in ((tone, "PASS"), (phrase, "FAIL"), (prefix * .5, "FAIL"), (band_word, "INCOMPLETE")):
            with self.subTest(extra_samples=len(sound), expected=expected):
                pcm = np.random.default_rng(83).normal(0, .00005, len(self.samples))
                first, other = round(9.5 * rate), round(18.0 * rate)
                pcm[first:first + len(phrase)] += phrase
                pcm[other:other + len(sound)] += sound
                result = audio.audible_case(proof, pcm, self.clips, self.delivery)
                self.assertEqual(result["result"], expected, result)
                if expected == "PASS":
                    self.assertGreater(result["unexpected_sound_windows"], 0)
                    self.assertEqual(result["post_phrase_speech"]["result"], "PASS")
                    self.assertTrue(all(row["detected"] for row in result["post_phrase_speech"]["probes"]))

    def test_speaker_zero_retains_its_broad_sound_requirement(self):
        rate = audio.SAMPLE_RATE
        pcm = np.random.default_rng(47).normal(0, .00005, len(self.samples))
        at = round(18.0 * rate)
        pcm[at:at + 441] += .05 * np.sin(2 * np.pi * 3124 * np.arange(441) / rate)
        proof = {**self.proof, "case": {**self.proof["case"], "speaker": 0, "detector": 4},
                 "post_phrase_policy": audio.POST_PHRASE_POLICY}
        positive = {"result": "PASS", "signal_rms": .05, "baseline_rms": .00005}
        muted = audio.muted_case((proof, pcm, self.delivery),
                                 [((proof, pcm, self.delivery), positive)] * 2, speech_suppression=True)
        self.assertEqual(muted["result"], "FAIL")
        self.assertIn("significant_sound_events", muted)

    def test_onset_interval_straddling_clear_is_incomplete_with_identity_retained(self):
        with mock.patch.object(audio, "phrase_observation", return_value={
                "result": "PASS", "start_s": 16.1, "duration_s": 2}):
            result = audio.audible_case(self.proof, self.samples, self.clips, self.delivery)
        self.assertEqual(result["phrase_identity"]["result"], "PASS")
        self.assertEqual(result["timely_onset"]["result"], "INCOMPLETE")
        self.assertEqual(result["phrase_completion"]["result"], "PASS")
        self.assertEqual(result["result"], "INCOMPLETE")

    def test_unidentified_phrase_cannot_grade_arbitrary_match_timing(self):
        with mock.patch.object(audio, "phrase_observation", return_value={
                "result": "INCOMPLETE", "start_s": 17.5, "duration_s": 8,
                "incomplete": ["positive acoustic control is too weak or overlaps the baseline"]}):
            result = audio.audible_case(self.proof, self.samples, self.clips, self.delivery)
        self.assertEqual(result["phrase_identity"]["result"], "INCOMPLETE")
        self.assertEqual(result["timely_onset"]["result"], "INCOMPLETE")
        self.assertEqual(result["phrase_completion"]["result"], "INCOMPLETE")
        self.assertEqual(result["result"], "INCOMPLETE")
        self.assertNotIn("host_onset_bounds_ns", result)


class SpeakerZeroSourceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        directory = Path(tmp.name)
        cls.controls = []
        for i, case in enumerate(audio.cases_at_level("audio", 50)[2:]):
            _, _, item, identity = fixture(directory, case, i)
            proof, samples, clips, delivery = audio.validate_phase(directory, item, case, identity)
            proof["post_phrase_policy"] = audio.POST_PHRASE_POLICY
            pcm = np.random.default_rng(17 + i).normal(0, .00005, len(samples))
            phrase = .3 * np.concatenate(clips).astype(np.float64) / 32768
            if case["label"] == "speaker_zero":
                cls.proof, cls.quiet, cls.delivery, cls.phrase = proof, pcm, delivery, phrase
                continue
            first = round(9.5 * audio.SAMPLE_RATE)
            pcm[first:first + len(phrase)] += phrase
            observation = audio.audible_case(proof, pcm, clips, delivery)
            if observation["result"] != "PASS":
                raise AssertionError(observation)
            cls.controls.append(((proof, pcm, delivery), observation))
        cls.proof["speaker_zero_source_policy"] = audio.SPEAKER_ZERO_SOURCE_POLICY

    def measure(self, pcm, *, proof=None, controls=None):
        return audio.muted_case((self.proof if proof is None else proof, pcm, self.delivery),
                                self.controls if controls is None else controls, speech_suppression=True)

    def test_calibrated_clean_and_lonely_or_repeated_office_sound(self):
        clear = self.measure(self.quiet)
        self.assertEqual(clear["result"], "PASS")
        ceiling = clear["speaker_peak_guard"]["maximum_discriminating_amplitude"]
        for count, burst in ((1, 1), (1, round(.004 * audio.SAMPLE_RATE)), (2, audio.SAMPLE_RATE // 10)):
            with self.subTest(count=count, burst=burst):
                pcm = self.quiet.copy()
                at = round(9.5 * audio.SAMPLE_RATE)
                pcm[at:at + burst] = 4 * ceiling
                if count == 2:
                    pcm[at + audio.SAMPLE_RATE:at + audio.SAMPLE_RATE + burst] = -4 * ceiling
                measured = self.measure(pcm)
                self.assertEqual((measured["result"], measured["speaker_source"]), ("INCOMPLETE", "unresolved"))
                if burst == 1:
                    self.assertEqual(measured["acoustic_result"], "PASS")
                    self.assertEqual(measured["speaker_peak_guard"]["recording_sample"], at)
                    self.assertEqual(measured["significant_sound_events"], [])
                else:
                    self.assertEqual(measured["acoustic_result"], "FAIL")
                    self.assertEqual(len(measured["significant_sound_events"]), count)
                    self.assertTrue(measured["acoustic_failures"])
                self.assertEqual(measured["failures"], [])

    def test_exact_ka_phrase_requires_matching_words_delivery_and_bracketing_controls(self):
        def phrase_at(t):
            pcm = self.quiet.copy()
            start = round(t * audio.SAMPLE_RATE)
            pcm[start:start + len(self.phrase)] += self.phrase
            return pcm

        pcm = phrase_at(9.5)
        measured = self.measure(pcm)
        self.assertEqual((measured["result"], measured["speaker_source"]), ("FAIL", "matched_alert_phrase"))
        witness = measured["speaker_phrase_evidence"]
        self.assertEqual([word["expected"] for word in witness["word_evidence"]],
                         ["band_ka", "tens_34", "digit_7", "tens_00", "dir_ahead"])
        self.assertEqual(witness["timely_onset"]["result"], "PASS")
        for word, event in zip(witness["word_evidence"], witness["above_limit_word_peaks"], strict=True):
            a, b = word["recording_sample_range"]
            lo, hi = event["peak_window_sample_range"]
            self.assertTrue(a <= lo < hi <= b)
        late = self.measure(phrase_at(18))
        self.assertEqual((late["result"], late["speaker_source"]), ("INCOMPLETE", "unresolved"))
        wrong_band = self.quiet.copy()
        other, _ = audio.reference_clips(audio.ASSETS, "k")
        other = .3 * np.concatenate(other).astype(np.float64) / 32768
        first = round(9.5 * audio.SAMPLE_RATE)
        wrong_band[first:first + len(other)] += other
        unrelated = self.measure(wrong_band)
        self.assertEqual((unrelated["result"], unrelated["speaker_source"]), ("INCOMPLETE", "unresolved"))
        wrong_peer = deepcopy(self.controls)
        wrong_peer[0][0][0]["admitted_target"]["address"] = "unrelated"
        for recording in (self.quiet, pcm):
            for controls in (list(reversed(self.controls)), wrong_peer):
                with self.subTest(quiet=recording is self.quiet):
                    denied = self.measure(recording, controls=controls)
                    self.assertEqual(denied["result"], "INCOMPLETE")
                    self.assertNotIn("speaker_source", denied)
                    self.assertIn("matching positive controls", denied["incomplete"][0])

    def test_enrolled_post_phrase_policy_alone_keeps_original_speaker_zero_grade(self):
        pcm = self.quiet.copy()
        at = round(9.5 * audio.SAMPLE_RATE)
        pcm[at:at + 441] = .04
        original = dict(self.proof)
        del original["speaker_zero_source_policy"]
        self.assertEqual(self.measure(pcm, proof=original)["result"], "FAIL")
        self.assertNotIn("speaker_source", self.measure(pcm, proof=original))


class FirstWordOpticalEvidenceTests(unittest.TestCase):
    registration = {"result": "PASS", "transform": {"kind": "dynamic_similarity",
        "crop_fractions": [.13584776, .18375252, .81380837, .59470611]}}

    def images(self):
        live = reader_fixtures.ReadReplayFieldsTest.radar_frame()
        live[188:278, 240:312] = 0
        live[203:227, 282:290] = (240, 100, 40)
        live[235:259, 282:290] = (240, 100, 40)
        live[420:440, 1060:1180] = (240, 240, 240)
        idle = np.zeros_like(live)
        # White counter/status control pixels are visible but intentionally
        # contain no readable orange digit. A clear must be identified using
        # the same complete visual absence observations as ordinary clearance.
        idle[200:220, 250:270] = (240, 240, 240)
        idle[309:317, 500:800] = (240, 100, 40)
        idle[420:440, 1060:1180] = (240, 240, 240)
        return live, idle

    def grade(self, image, *, omitted=None):
        _, idle = self.images()
        reference = [{"time_s": float(i), **encounter.observe_frame(idle, self.registration)} for i in range(3)]
        registration = self.registration

        class NativeFrames:
            def native_observations(self, low, high, observe, *, allow_missing=False):
                self.assertions = (low, high, allow_missing)
                return [{"host_monotonic_ns": 1_000_000_000 + i * 5_000_000,
                         "video_pts_seconds": i / 200, "frame_seq": 100 + i,
                         "source_frame": {"frame_seq": 100 + i},
                         **observe(image, registration)} for i in range(10) if i != omitted]

        proof = {"case": {"band": "K", "frequency": 24150}}
        return encounter.speech_live(NativeFrames(), proof, [1_015_000_000, 1_025_000_000], idle_reference=reference)

    def test_complete_primary_must_remain_visible_through_first_word_interval(self):
        live, _ = self.images()
        result = self.grade(live)
        self.assertEqual(result["result"], "PASS", result)
        self.assertEqual(result["source_frame_range"], [103, 105])

    def test_visible_idle_at_first_word_is_a_failure_with_pixel_evidence(self):
        _, idle = self.images()
        observed = encounter.observe_primary(idle, self.registration)
        self.assertTrue(all(observed[field] is None for field in ("band", "frequency", "direction", "counter")))
        result = self.grade(idle)
        self.assertEqual(result["result"], "FAIL", result)
        self.assertTrue(any("visibly absent" in row["reason"] for row in result["failures"]))

    def test_black_or_missing_exposure_cannot_claim_a_live_first_word(self):
        live, idle = self.images()
        black = self.grade(np.zeros_like(idle))
        self.assertEqual(black["result"], "INCOMPLETE", black)
        missing = self.grade(live, omitted=4)
        self.assertEqual(missing["result"], "INCOMPLETE", missing)
        self.assertIn("missing native exposure during the first-word interval", missing["incomplete"])

    def test_content_readable_before_request_cannot_establish_a_response_to_that_request(self):
        live, _ = self.images()
        rows = [{"host_monotonic_ns": 990_000_000 + i * 5_000_000,
                 "video_pts_seconds": i / 200, "frame_seq": 100 + i,
                 "source_frame": {"frame_seq": 100 + i},
                 **encounter.observe_primary(live if i else np.zeros_like(live), self.registration)}
                for i in range(8)]
        result = encounter.grade_onset(rows, {"band": "k", "frequency": "24.150", "direction": "FRONT",
            "counter": "1"}, 1_000_000_000, 1_000_500_000)
        self.assertNotEqual(result["result"], "PASS", result)
        for measurement in result["measurements"].values():
            self.assertNotEqual(measurement["result"], "PASS", measurement)
            self.assertLess(measurement["host_onset_bounds_ns"][1], result["request_start_ns"])


if __name__ == "__main__":
    unittest.main()
