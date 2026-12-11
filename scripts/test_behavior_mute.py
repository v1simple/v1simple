"""Exercise the detector-zero oracle with shipped voice clips and noise."""
from pathlib import Path
import sys
import unittest

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
from behavior_audio import ASSETS, SAMPLE_RATE, reference_clips
from behavior_mute import grade_post_phrase_speech, grade_suppressed_voice, prefix_evidence


class DetectorMuteTests(unittest.TestCase):
    def setUp(self):
        parts, _ = reference_clips(ASSETS, "k")
        self.prefix = np.concatenate(parts[:2]).astype(float) / 131072
        self.band = parts[0].astype(float) / 131072
        self.speech = np.concatenate(parts).astype(float) / 131072
        self.background = np.random.default_rng(11).normal(0, .00022, 7 * SAMPLE_RATE)
        self.controls = [("before", "k", self.speech), ("after", "k", self.speech)]

    def mix(self, sound):
        samples = self.background.copy()
        at = SAMPLE_RATE + 23
        samples[at:at + len(sound)] += sound
        return samples

    def test_room_noise_passes_with_discriminating_speech_controls(self):
        t = np.arange(SAMPLE_RATE // 20) / SAMPLE_RATE
        result = grade_suppressed_voice(self.mix(.01 * np.sin(600 * t)), self.controls, target="k")
        self.assertEqual(result["result"], "PASS", result)
        self.assertGreaterEqual(len(result["probes"]), 10)
        self.assertTrue(all(probe["detected"] for probe in result["probes"]))

    def test_complete_and_truncated_alert_fail(self):
        for sound in (self.speech, self.prefix * .5):
            with self.subTest(samples=len(sound)):
                result = grade_suppressed_voice(self.mix(sound), self.controls, target="k")
                self.assertEqual(result["result"], "FAIL", result)
                self.assertEqual(result["observed"]["prefixes"][0]["phrase"], "k")

    def test_a_lone_band_word_leaves_the_source_uncertain(self):
        result = grade_suppressed_voice(self.mix(self.band), self.controls, target="k")
        self.assertEqual(result["result"], "INCOMPLETE", result)
        self.assertTrue(result["observed"]["isolated_band_words"])

    def test_reversed_prefix_does_not_identify_an_alert(self):
        self.assertFalse(prefix_evidence(self.mix(self.prefix[::-1]))["prefixes"])

    def test_no_identified_post_phrase_speech_cannot_pass_if_noise_masks_control(self):
        masked = np.random.default_rng(1).normal(0, .07, 7 * SAMPLE_RATE)
        report = grade_post_phrase_speech(masked, self.prefix, "k", quiet_limit=.001)
        self.assertEqual(report["result"], "INCOMPLETE", report)
        self.assertFalse(report["observed"]["prefixes"])
        self.assertTrue(report["probes"])
        self.assertTrue(any(not probe["detected"] for probe in report["probes"]))

    def test_dead_microphone_after_a_good_phrase_cannot_pass(self):
        for tail in (np.zeros_like(self.background), self.background.copy()):
            tail[2 * SAMPLE_RATE:3 * SAMPLE_RATE] = 0.
            result = grade_post_phrase_speech(tail, self.prefix, "k", quiet_limit=.001)
            self.assertEqual(result["result"], "INCOMPLETE", result)
            self.assertIn("Digitally flat", result["reason"])

    def test_louder_tone_cannot_hide_a_second_masking_event_between_fixed_probes(self):
        tail = np.random.default_rng(42).normal(0, .00022, 12 * SAMPLE_RATE)
        tail[SAMPLE_RATE:2 * SAMPLE_RATE] += .5 * np.sin(2 * np.pi * 3100 * np.arange(SAMPLE_RATE) / SAMPLE_RATE)
        first = 4 * SAMPLE_RATE
        tail[first:first + len(self.prefix)] += np.random.default_rng(1).normal(0, .09, len(self.prefix))
        result = grade_post_phrase_speech(tail, self.prefix, "k", quiet_limit=.001)
        self.assertEqual(result["result"], "INCOMPLETE", result)
        self.assertTrue(any(not p["detected"] for p in result["probes"]))

    def test_band_word_cut_off_by_the_recording_end_cannot_pass(self):
        tail = self.background.copy()
        count = round(.35 * SAMPLE_RATE)
        tail[-count:] += self.band[:count]
        result = grade_post_phrase_speech(tail, self.prefix, "k", quiet_limit=.001)
        self.assertNotEqual(result["result"], "PASS", result)

    def test_missing_or_insensitive_controls_cannot_pass(self):
        weak = [(label, phrase, speech * .001) for label, phrase, speech in self.controls]
        for probes in (self.controls[:1], weak):
            with self.subTest(probes=len(probes)):
                result = grade_suppressed_voice(self.background, probes, target="k")
                self.assertEqual(result["result"], "INCOMPLETE", result)
        for samples in (np.zeros_like(self.background), np.full_like(self.background, np.nan)):
            self.assertEqual(grade_suppressed_voice(samples, self.controls, target="k")["result"], "INCOMPLETE")


if __name__ == "__main__":
    unittest.main()
