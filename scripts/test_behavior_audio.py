#!/usr/bin/env python3
"""Independent acoustic-oracle controls; no microphone, playback or DUT access."""
from pathlib import Path
import json
import sys
import tempfile
import time
import unittest
from unittest.mock import Mock, patch
import wave

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts/bench"))
import behavior_audio as audio


def recording(clips, *, gain=.3, noise=.00005, echo=False, duplicate=False):
    source = np.concatenate(clips).astype(np.float64) / 32768
    if echo:
        impulse = np.zeros(180)
        impulse[0], impulse[43], impulse[129] = 1., .3, -.12
        source = np.convolve(source, impulse)
    phrase = gain * source
    parts = [np.zeros(audio.SAMPLE_RATE * 3), phrase, np.zeros(audio.SAMPLE_RATE * 3)]
    if duplicate:
        parts += [phrase, np.zeros(audio.SAMPLE_RATE * 3)]
    data = np.concatenate(parts)
    return data + np.random.default_rng(77).normal(0, noise, len(data))


class AudioOracleTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.assets = ROOT / "tools/freq_audio/mulaw"
        cls.ka, cls.hashes = audio.reference_clips(cls.assets, "ka")
        cls.k, _ = audio.reference_clips(cls.assets, "k")
        cls.x, _ = audio.reference_clips(cls.assets, "x")

    def test_fixed_warmup_does_not_mask_sustained_noise_or_late_emission(self):
        rate = audio.SAMPLE_RATE
        original = recording(self.ka)
        original[:rate//2] = .09
        window = (3*rate, len(original))
        calibrated = audio.phrase_observation(original, self.ka, observation=window, settled_baseline=True)
        self.assertEqual(calibrated["result"], "PASS")
        self.assertGreater(audio.phrase_observation(original, self.ka, observation=window)["baseline_rms"],
                           calibrated["baseline_rms"] * 50)
        noisy = original.copy()
        noisy[:3*rate] = np.random.default_rng(77).normal(0,.03,3*rate)
        self.assertNotEqual(audio.phrase_observation(noisy,self.ka,observation=window,
                                                   settled_baseline=True)["result"], "PASS")
        late = original.copy()
        late[-rate:-rate//2] = .05
        self.assertNotEqual(audio.phrase_observation(late,self.ka,observation=window,
                                                   settled_baseline=True)["result"], "PASS")
        muted = original[rate:3*rate].copy()
        muted[rate:rate+441] += .05
        self.assertEqual(audio.silence_observation(muted,[calibrated,calibrated])["result"], "FAIL")
        with self.assertRaises(audio.Incomplete):
            audio.phrase_observation(original,self.ka,observation=(rate,len(original)),settled_baseline=True)
        for invalid in (original[:rate],np.zeros(3*rate)):
            with self.assertRaises(audio.Incomplete):
                audio.fixed_noise_calibration(invalid)

    def test_independent_mulaw_formula_known_endpoints(self):
        self.assertEqual(audio.decode_mulaw(bytes([0, 128, 127, 255])).tolist(), [-32124, 32124, 0, 0])

    def test_identifies_every_clip_through_gain_noise_and_room_echo(self):
        for phrase in (self.ka, self.k, self.x):
            with self.subTest(phrase=phrase[0].size):
                result = audio.phrase_observation(recording(phrase, gain=.16, echo=True), phrase)
                self.assertEqual(result["result"], "PASS", result)
                self.assertEqual(len(result["clip_scores"]), 5)
                self.assertAlmostEqual(result["start_s"], 3., delta=.05)

    def test_wrong_band_and_frequency_cannot_pass(self):
        result = audio.phrase_observation(recording(self.x), self.ka)
        self.assertNotEqual(result["result"], "PASS", result)

    def test_single_wrong_digit_cannot_hide_in_correct_phrase(self):
        wrong = list(self.ka)
        wrong[2] = audio.decode_mulaw((self.assets / "digit_1.mul").read_bytes())
        result = audio.phrase_observation(recording(wrong), self.ka)
        self.assertNotEqual(result["result"], "PASS", result)

    def test_isolated_wrong_band_or_direction_cannot_hide_in_correct_phrase(self):
        replacements = {
            0: ("band_k", "band_ka", "band_x", "band_ku", "band_photo", "band_laser"),
            4: ("dir_ahead", "dir_side", "dir_behind"),
        }
        for phrase, clips in (("ka", self.ka), ("k", self.k), ("x", self.x)):
            for position, names in replacements.items():
                for name in names:
                    if name == audio.CLIPS[phrase][position]:
                        continue
                    with self.subTest(phrase=phrase, wrong_clip=name):
                        wrong = list(clips)
                        wrong[position] = audio.decode_mulaw((self.assets / (name + ".mul")).read_bytes())
                        result = audio.phrase_observation(recording(wrong), clips)
                        self.assertNotEqual(result["result"], "PASS", result)

    def test_similar_wrong_frequency_digit_cannot_pass(self):
        # Both previously exceeded the phrase and expected-clip similarity
        # thresholds even though the actual frequency was different.
        for name in ("digit_5", "digit_9"):
            with self.subTest(wrong_clip=name):
                wrong = list(self.ka)
                wrong[2] = audio.decode_mulaw((self.assets / (name + ".mul")).read_bytes())
                result = audio.phrase_observation(recording(wrong), self.ka)
                self.assertNotEqual(result["result"], "PASS", result)

    def test_missing_direction_cannot_pass(self):
        result = audio.phrase_observation(recording(self.ka[:-1]), self.ka)
        self.assertNotEqual(result["result"], "PASS", result)

    def test_bounded_quiet_pause_can_match_the_complete_word_sequence(self):
        pause = np.zeros(round(.114 * audio.SAMPLE_RATE), dtype=np.int16)
        words = [*self.ka[:3], pause, *self.ka[3:]]
        result = audio.phrase_observation(recording(words, gain=.2, noise=.0015, echo=True), self.ka)
        self.assertEqual(result["result"], "PASS", result)
        self.assertLess(result["phrase_score"], audio.MIN_PHRASE_SCORE)
        self.assertGreater(result["aligned_phrase_score"], .9)
        self.assertAlmostEqual(result["inter_word_gap_s"][2], .114, delta=.015)

    def test_aligned_sequence_rejects_wrong_digit_extra_speech_and_bad_pauses(self):
        pause = np.zeros(round(.114 * audio.SAMPLE_RATE), dtype=np.int16)
        noisy_pause = (10000 * np.sin(np.arange(len(pause)) * .13)).astype(np.int16)
        long_pause = np.zeros(round(.22 * audio.SAMPLE_RATE), dtype=np.int16)
        digit_nine = audio.decode_mulaw((self.assets / "digit_9.mul").read_bytes())
        cases = (
            ("wrong digit", [*self.ka[:2], digit_nine, pause, *self.ka[3:]], False),
            ("wrong order", [*self.ka[:3], pause, self.ka[4], self.ka[3]], False),
            ("noisy pause", [*self.ka[:3], noisy_pause, *self.ka[3:]], False),
            ("overlong pause", [*self.ka[:3], long_pause, *self.ka[3:]], False),
            ("repeated sequence", [*self.ka[:3], pause, *self.ka[3:]], True),
        )
        for name, words, duplicate in cases:
            with self.subTest(case=name):
                result = audio.phrase_observation(recording(words, duplicate=duplicate), self.ka)
                self.assertNotEqual(result["result"], "PASS", result)

    def test_ambient_sound_outside_the_cue_window_cannot_claim_a_duplicate(self):
        recorded = recording(self.ka, duplicate=True)
        rate = audio.SAMPLE_RATE
        end = round((3 + sum(len(clip) for clip in self.ka) / rate + 1) * rate)
        before = recorded.copy()
        before[round(2.2 * rate):round(2.4 * rate)] += .025
        result = audio.phrase_observation(before, self.ka, observation=(round(2.8 * rate), end))
        self.assertEqual(result["result"], "PASS", result)
        self.assertEqual(result["unexpected_sound_windows"], 0)
        self.assertNotEqual(audio.phrase_observation(before, self.ka)["result"], "PASS")

    def test_duplicate_complete_announcement_fails(self):
        result = audio.phrase_observation(recording(self.ka, duplicate=True), self.ka)
        self.assertEqual(result["result"], "FAIL", result)
        self.assertIn("another complete announcement was detected", result["failures"])

    def test_correct_phrase_then_different_unrequested_announcement_cannot_pass(self):
        extra = np.concatenate([.3 * np.concatenate(self.x).astype(np.float64) / 32768,
                                np.zeros(audio.SAMPLE_RATE * 3)])
        extra += np.random.default_rng(78).normal(0, .00005, len(extra))
        result = audio.phrase_observation(np.concatenate([recording(self.ka), extra]), self.ka)
        self.assertNotEqual(result["result"], "PASS", result)

    def test_dead_microphone_cannot_pass_audible_or_silent_cases(self):
        dead = np.zeros(audio.SAMPLE_RATE * 12)
        positive = audio.phrase_observation(dead, self.ka)
        self.assertEqual(positive["result"], "INCOMPLETE")
        self.assertEqual(audio.silence_observation(dead, [positive, positive])["result"], "INCOMPLETE")

    def test_zero_volume_requires_two_good_positive_controls(self):
        positive = audio.phrase_observation(recording(self.ka), self.ka)
        quiet = recording([np.zeros(audio.SAMPLE_RATE * 2, dtype=np.int16)])
        self.assertEqual(audio.silence_observation(quiet, [positive])["result"], "INCOMPLETE")
        self.assertEqual(audio.silence_observation(quiet, [positive, positive])["result"], "PASS")

    def test_flat_microphone_only_during_silence_cannot_use_adjacent_positive_controls(self):
        positive = audio.phrase_observation(recording(self.ka), self.ka)
        self.assertEqual(positive["result"], "PASS", positive)
        # A recorder can remain alive and produce correctly sized PCM while
        # its input disappears. Other captures cannot validate these samples.
        for level in (0., 3 / 32768):
            with self.subTest(level=level):
                dead = np.full(audio.SAMPLE_RATE * 12, level)
                result = audio.silence_observation(dead, [positive, positive])
                self.assertEqual(result["result"], "INCOMPLETE", result)

    def test_audible_output_in_zero_volume_case_fails(self):
        positive = audio.phrase_observation(recording(self.ka), self.ka)
        result = audio.silence_observation(recording(self.k, gain=.06), [positive, positive])
        self.assertEqual(result["result"], "FAIL", result)

    def test_silence_report_maps_loud_window_to_recording_time(self):
        control = {"result": "PASS", "baseline_rms": .0001, "signal_rms": .1}
        size, rate = audio.QUIET_WINDOW_SAMPLES, audio.SAMPLE_RATE
        samples = np.concatenate((np.zeros(size), np.full(size, .03), np.zeros(size)))
        result = audio.silence_observation(samples, [control, control], sample_offset=rate * 5)
        self.assertEqual(result["windows_over_limit"], 1)
        window, = result["over_limit_window_details"]
        self.assertEqual(window["recording_intervals_s"], [[5 + size / rate, 5 + 2 * size / rate]])
        self.assertAlmostEqual(window["rms"], .03)

    def test_twenty_ms_burst_has_one_verdict_across_the_diagnostic_grid(self):
        control = {"result": "PASS", "baseline_rms": .0001, "signal_rms": .068}
        rate, size = audio.SAMPLE_RATE, audio.BURST_WINDOW_SAMPLES
        quiet = np.tile([1 / 32768, -1 / 32768], rate)
        untouched = quiet.copy()
        self.assertEqual(audio.silence_observation(quiet, [control, control])["result"], "PASS")
        tone = .035 * np.sin(2 * np.pi * 1000 * np.arange(size) / rate)
        # Include both positions of the reported 25 ms boundary failure, then
        # sweep different alignments throughout the entire old 50 ms grid.
        offsets = [11350, 11902, *range(11020, 12122, 73), 0, len(quiet) - size]
        for offset in offsets:
            with self.subTest(offset=offset):
                samples = quiet.copy()
                samples[offset:offset + size] += tone
                result = audio.silence_observation(samples, [control, control], sample_offset=rate * 7)
                self.assertEqual(result["result"], "FAIL", result)
                event, = result["significant_sound_events"]
                first, last = event["peak_window_sample_range"]
                self.assertEqual(last - first, size)
                self.assertGreater(event["peak_window_rms"], result["quiet_rms_limit"])
                self.assertGreaterEqual(first, rate * 7)
                self.assertLessEqual(last, rate * 7 + len(samples))
        np.testing.assert_array_equal(quiet, untouched)

    def test_silence_uses_twenty_ms_energy_instead_of_counting_loud_windows(self):
        control = {"result": "PASS", "baseline_rms": .0001, "signal_rms": .1}
        rate = audio.SAMPLE_RATE
        quiet = np.tile([1 / 32768, -1 / 32768], rate)
        # A brief loud burst can carry more than the admitted 20 ms energy;
        # a long sub-threshold sound cannot accumulate unrelated window votes.
        brief = quiet.copy()
        brief[rate:rate + round(.001 * rate)] += .1
        result = audio.silence_observation(brief, [control, control])
        self.assertEqual(result["result"], "FAIL", result)
        self.assertEqual(len(result["significant_sound_events"]), 1)
        below = np.tile([.0039, -.0039], rate)
        self.assertEqual(audio.silence_observation(below, [control, control])["result"], "PASS")
        above = np.tile([.0041, -.0041], rate)
        result = audio.silence_observation(above, [control, control])
        self.assertEqual(result["result"], "FAIL", result)
        self.assertEqual(len(result["significant_sound_events"]), 1)

    def test_separate_bursts_have_separate_source_sample_witnesses(self):
        control = {"result": "PASS", "baseline_rms": .0001, "signal_rms": .1}
        rate, size = audio.SAMPLE_RATE, audio.BURST_WINDOW_SAMPLES
        samples = np.tile([1 / 32768, -1 / 32768], rate)
        for offset in (rate // 2, rate):
            samples[offset:offset + size] += .025
        result = audio.silence_observation(samples, [control, control], sample_offset=rate * 5)
        self.assertEqual(result["result"], "FAIL", result)
        first, second = result["significant_sound_events"]
        self.assertLess(first["supporting_sample_range"][1], second["supporting_sample_range"][0])
        for event in (first, second):
            self.assertEqual(event["peak_window_recording_interval_s"],
                             [value / rate for value in event["peak_window_sample_range"]])

    def test_report_does_not_assign_sound_to_excluded_samples(self):
        size, rate = audio.QUIET_WINDOW_SAMPLES, audio.SAMPLE_RATE
        first = (0, size // 2)
        second = (rate, rate + size // 2)
        window, = audio.over_limit_windows(np.array([.03]), .02, (first, second))
        self.assertEqual(window["recording_intervals_s"], [[0., first[1] / rate], [1., second[1] / rate]])

    def test_high_noise_rejects_test_setup(self):
        result = audio.phrase_observation(recording(self.ka, gain=.03, noise=.03), self.ka)
        self.assertEqual(result["result"], "INCOMPLETE", result)

    def test_wav_contract_rejects_wrong_rate_and_truncation(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "input.wav"
            with wave.open(str(path), "wb") as stream:
                stream.setnchannels(1); stream.setsampwidth(2); stream.setframerate(48000)
                stream.writeframes(bytes(96000))
            with self.assertRaises(audio.Incomplete):
                audio.read_recording(path)
            with wave.open(str(path), "wb") as stream:
                stream.setnchannels(1); stream.setsampwidth(2); stream.setframerate(audio.SAMPLE_RATE)
                stream.writeframes(bytes(audio.SAMPLE_RATE * 2))
            path.write_bytes(path.read_bytes()[:-100])
            with self.assertRaises(audio.Incomplete):
                audio.read_recording(path)


class LaserCountOracleTests(unittest.TestCase):
    short = ("band_laser", "dir_ahead")
    full = (*short, "digit_2", "bogeys")
    radar = ("band_k", "dir_ahead", "digit_2", "bogeys")

    @staticmethod
    def capture(words, **options):
        clips = [audio.decode_mulaw((audio.ASSETS / (name + ".mul")).read_bytes()) for name in words]
        samples = recording(clips, **options)
        return samples, (round(2.6 * audio.SAMPLE_RATE), len(samples))

    @classmethod
    def setUpClass(cls):
        cls.controls = []
        for gain, echo in ((.25, False), (.30, True)):
            samples, observation = cls.capture(cls.radar, gain=gain, echo=echo)
            cls.controls.append(audio.count_reference_observation(samples, observation=observation,
                                                                   clip_names=cls.radar))

    def grade(self, samples, interval, count=True):
        return audio.laser_count_observation(samples, observation=interval, expected_count=count,
                                            count_reference=self.controls)

    def test_release_and_fixed_hypotheses_grade_the_same_audio_oppositely(self):
        for control in self.controls:
            self.assertEqual(control["result"], "PASS", control)
            self.assertGreater(control["signal_rms"], control["baseline_rms"])
        for echo in (False, True):
            for has_count, words in ((False, self.short), (True, self.full)):
                data, interval = self.capture(words, echo=echo)
                for expected in (False, True):
                    with self.subTest(echo=echo, words=words, expected=expected):
                        result = self.grade(data, interval, count=expected)
                        self.assertEqual(result["result"], "PASS" if has_count == expected else "FAIL", result)
                        self.assertEqual(result["observed_words"], list(words))
                        self.assertEqual(result["observed_count"], 2 if has_count else 0)
                        if has_count:
                            noun = result["two_bogeys"]["clip_identity"][-1]
                            self.assertNotEqual(noun["competitor"], "bogeys")
                            self.assertTrue((audio.ASSETS / (noun["competitor"] + ".mul")).is_file())
                            self.assertGreaterEqual(noun["margin"], audio.MIN_IDENTITY_MARGIN)
                        else:
                            self.assertEqual(result["suffix_quiet"]["significant_sound_events"], [])

    def test_other_numbers_must_form_their_own_complete_phrases(self):
        for value in range(17):
            if value == 2:
                continue
            number = f"digit_{value}" if value < 10 else f"tens_{value}"
            words = (*self.short, number, "bogeys")
            samples, interval = self.capture(words, echo=True)
            with self.subTest(count=value):
                result = self.grade(samples, interval)
                self.assertEqual(result["result"], "FAIL", result)
                self.assertEqual(result["observed_words"], list(words))
                self.assertEqual(result["observed_count"], value)
                self.assertEqual(self.grade(samples, interval, count=False)["result"], "FAIL")

    def test_partial_reordered_duplicate_or_wrong_direction_is_inconclusive(self):
        for words in ((*self.short, "digit_2"), (*self.short, "bogeys"), (*self.short, "bogeys", "digit_2"),
                      ("band_laser", "dir_side", "digit_2", "bogeys"), (*self.full, *self.full)):
            samples, interval = self.capture(words)
            with self.subTest(words=words):
                result = self.grade(samples, interval, count=False)
                self.assertEqual(result["result"], "INCOMPLETE", result)
                self.assertIsNone(result["observed_count"])

    def test_only_the_admitted_cue_can_supply_a_target_or_count(self):
        samples, _ = self.capture(self.full)
        # Only the first asset starts in this cue. Its suffix is outside.
        first = round(2.6 * audio.SAMPLE_RATE)
        for end in (3.0, 3.8, 4.2):
            result = self.grade(samples, (first, round(end * audio.SAMPLE_RATE)))
            self.assertEqual(result["result"], "INCOMPLETE", result)
            self.assertIsNone(result["observed_count"])
        # Long enough for a whole phrase. Put the real phrase immediately
        # beyond the right boundary, then immediately before the left one.
        quiet = np.random.default_rng(71).normal(0, .00005, 3 * audio.SAMPLE_RATE)
        late = np.r_[samples[:3*audio.SAMPLE_RATE], quiet, samples[3*audio.SAMPLE_RATE:]]
        early_end = 3 * audio.SAMPLE_RATE + sum((audio.ASSETS / (n + ".mul")).stat().st_size for n in self.full)
        for data, interval in ((late, (first, 6 * audio.SAMPLE_RATE)), (samples, (early_end, len(samples)))):
            result = self.grade(data, interval)
            self.assertEqual(result["result"], "INCOMPLETE", result)
            self.assertIsNone(result["observed_count"])

    def test_weak_capture_partial_dropout_and_noisy_tail_cannot_prove_an_omission(self):
        clean, interval = self.capture(self.short)
        rate = audio.SAMPLE_RATE
        rng = np.random.default_rng(52)
        bad_tail = clean.copy()
        bad_tail[5*rate:5*rate + rate//3] = rng.normal(0, .015, rate//3)
        dropout = clean.copy()
        dropout[5*rate:5*rate + rate//3] = 2 / 32768
        weak, weak_interval = self.capture(self.full, gain=.004, noise=.002)
        for samples, window in ((np.zeros_like(clean), interval), (rng.normal(0, .001, len(clean)), interval),
                                (bad_tail, interval), (dropout, interval), (weak, weak_interval)):
            result = self.grade(samples, window, count=False)
            self.assertEqual(result["result"], "INCOMPLETE", result)
            self.assertIsNone(result["observed_count"])

    def test_missing_or_failed_positive_controls_leave_both_hypotheses_open(self):
        samples, interval = self.capture(self.short)
        wrong, other_interval = self.capture(self.radar[:-1])
        failed = audio.count_reference_observation(wrong, observation=other_interval, clip_names=self.radar)
        self.assertEqual(failed["result"], "INCOMPLETE", failed)
        for controls in ([], self.controls[:1], [self.controls[0], failed]):
            result = audio.laser_count_observation(samples, observation=interval, expected_count=True,
                                                  count_reference=controls)
            self.assertEqual(result["result"], "INCOMPLETE", result)
            self.assertIsNone(result["observed_count"])

    def test_faint_count_words_below_quiet_limit_cannot_fill_a_short_control(self):
        clips = [audio.decode_mulaw((audio.ASSETS / (name + ".mul")).read_bytes()) for name in self.full]
        faint = [clip.astype(float) * .01 for clip in clips[2:]]
        pause = np.zeros(audio.SAMPLE_RATE)
        for tail in (faint, [pause, *faint], [pause, faint[-1]]):
            samples = recording([*clips[:2], *tail])
            result = self.grade(samples, (round(2.6 * audio.SAMPLE_RATE), len(samples)), count=False)
            self.assertEqual(result["result"], "INCOMPLETE", result)
            self.assertIsNone(result["observed_count"])
            self.assertGreaterEqual(result["possible_suffix_word"]["score"], audio.MIN_CLIP_SCORE)


class MicrophoneLifecycleTests(unittest.TestCase):
    def recorder(self, directory):
        with patch.object(audio.shutil, "which", return_value="/bin/echo"):
            recorder = audio.MicrophoneCapture(Path(directory) / "capture", "Test microphone")
        recorder.started_ns = 100
        end = time.monotonic_ns()
        recorder.started_ns = end - 2_100_000_000
        recorder.first_host_ns = end - 2_000_000_000
        recorder.ready_ns = recorder.first_host_ns + 200_000_000
        recorder.ready_media_s = .2
        with wave.open(str(recorder.directory / "microphone.wav"), "wb") as stream:
            stream.setnchannels(1); stream.setsampwidth(2); stream.setframerate(audio.SAMPLE_RATE)
            stream.writeframes(bytes(audio.SAMPLE_RATE * 4))
        fmt = {"sample_rate": 48000, "channels": 1, "bits_per_channel": 16}
        rows = [{"schema_version": 1, "event": "audio_buffer", "status": "written", "buffer_seq": index + 1,
                 "source_format": fmt, "source_sample_frames": 48000,
                 "source_pts_value": (100 + index) * 48000, "source_pts_timescale": 48000,
                 "source_duration_value": 48000, "source_duration_timescale": 48000,
                 "audio_pts_value": index * 48000, "audio_pts_timescale": 48000,
                 "callback_host_ns": recorder.first_host_ns + (index+1) * 1_000_000_000,
                 "host_start_ns": recorder.first_host_ns + index * 1_000_000_000,
                 "host_end_ns": recorder.first_host_ns + (index+1) * 1_000_000_000} for index in range(2)]
        (recorder.directory / "audio_timing.ndjson").write_text("".join(json.dumps(row)+"\n" for row in rows))
        summary = {"schema_version": 1, "result": "CAPTURED", "reason": "none", "shutdown_reason": "q",
                   "source_clock": "avcapture_session_synchronization_clock", "timing_errors": 0, "writer_drops": 0,
                   "encoded_sample_frames": audio.SAMPLE_RATE * 2, "source_buffers": 2,
                   "source_format": fmt, "source_sample_frames": 96000, "source_duration_s": 2., "duration_s": 2.,
                   "first_host_ns": recorder.first_host_ns, "last_host_ns": end}
        (recorder.directory / "native_summary.json").write_text(json.dumps(summary))
        return recorder

    def test_early_clean_exit_cannot_qualify_partial_recording(self):
        with tempfile.TemporaryDirectory() as directory:
            recorder = self.recorder(directory)
            recorder.process = Mock(returncode=0)
            recorder.process.poll.return_value = 0
            result = recorder.finish(True)
            self.assertEqual(result["result"], "INCOMPLETE")
            self.assertIn("stopped before", result["errors"][0])
            recorder.process.communicate.assert_not_called()

    def test_bounded_stop_records_time_binding_and_is_idempotent(self):
        with tempfile.TemporaryDirectory() as directory:
            recorder = self.recorder(directory)
            recorder.process = Mock(returncode=0)
            recorder.process.poll.return_value = None
            result = recorder.finish(True)
            self.assertEqual(result["result"], "CAPTURED")
            self.assertEqual((result["ready_host_ns"], result["ready_media_s"]), (recorder.ready_ns, .2))
            self.assertIs(recorder.finish(True), result)
            recorder.process.communicate.assert_called_once_with(b"q\n", timeout=5)

    def test_failed_case_cannot_qualify_a_good_recording(self):
        with tempfile.TemporaryDirectory() as directory:
            recorder = self.recorder(directory)
            recorder.process = Mock(returncode=0)
            recorder.process.poll.return_value = None
            self.assertEqual(recorder.finish(False)["result"], "INCOMPLETE")

    def test_lost_native_samples_cannot_hide_behind_successful_writer(self):
        with tempfile.TemporaryDirectory() as directory:
            recorder = self.recorder(directory)
            path = recorder.directory / "audio_timing.ndjson"
            rows = [json.loads(line) for line in path.read_text().splitlines()]
            rows[1]["source_pts_value"] += 1
            path.write_text("".join(json.dumps(row)+"\n" for row in rows))
            with self.assertRaisesRegex(audio.Incomplete, "missing, overlapping"):
                audio.verify_native_recording(recorder.directory, audio.SAMPLE_RATE * 2)

    def test_host_clock_refinement_retains_full_measured_uncertainty(self):
        with tempfile.TemporaryDirectory() as directory:
            recorder = self.recorder(directory)
            path = recorder.directory / "audio_timing.ndjson"
            rows = [json.loads(line) for line in path.read_text().splitlines()]
            rows[1]["host_start_ns"] -= 100_000
            rows[1]["host_end_ns"] -= 100_000
            path.write_text("".join(json.dumps(row)+"\n" for row in rows))
            summary_path = recorder.directory / "native_summary.json"
            summary = json.loads(summary_path.read_text())
            summary["last_host_ns"] -= 100_000
            summary_path.write_text(json.dumps(summary))
            result = audio.verify_native_recording(recorder.directory, audio.SAMPLE_RATE * 2)
            self.assertEqual(result["origin_min_host_ns"], recorder.first_host_ns - 100_001)
            self.assertEqual(result["origin_max_host_ns"], recorder.first_host_ns + 1)

    def test_retimed_source_gap_cannot_pass_with_correct_wav_length(self):
        with tempfile.TemporaryDirectory() as directory:
            recorder = self.recorder(directory)
            path = recorder.directory / "audio_timing.ndjson"
            rows = [json.loads(line) for line in path.read_text().splitlines()]
            rows[1]["audio_pts_value"] += 1
            path.write_text("".join(json.dumps(row)+"\n" for row in rows))
            with self.assertRaisesRegex(audio.Incomplete, "missing, overlapping"):
                audio.verify_native_recording(recorder.directory, audio.SAMPLE_RATE * 2)

    def test_short_wav_cannot_pass_native_complete_summary(self):
        with tempfile.TemporaryDirectory() as directory:
            recorder = self.recorder(directory)
            with self.assertRaisesRegex(audio.Incomplete, "differs from the WAV"):
                audio.verify_native_recording(recorder.directory, audio.SAMPLE_RATE)

    def test_unwritten_native_buffer_cannot_qualify_capture(self):
        with tempfile.TemporaryDirectory() as directory:
            recorder = self.recorder(directory)
            path = recorder.directory / "audio_timing.ndjson"
            rows = [json.loads(line) for line in path.read_text().splitlines()]
            rows[0]["status"] = "failed"
            path.write_text("".join(json.dumps(row)+"\n" for row in rows))
            with self.assertRaises(audio.Incomplete):
                audio.verify_native_recording(recorder.directory, audio.SAMPLE_RATE * 2)


if __name__ == "__main__":
    unittest.main()
