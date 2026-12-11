"""Check prospective mute grading against wrong-band announcements and partial voice output."""
from pathlib import Path
import sys
import unittest

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
from behavior_audio import ASSETS, SAMPLE_RATE, decode_mulaw, reference_clips, rms
from behavior_mute import grade_suppressed_voice, prefix_evidence


class VoiceInventoryTests(unittest.TestCase):
    def setUp(self):
        self.background = np.random.default_rng(19).normal(0, .00009, 6 * SAMPLE_RATE)
        words, _ = reference_clips(ASSETS, "k")
        self.control = np.concatenate(words).astype(float) / 2**17
        self.controls = [("before", "k", self.control), ("recovery", "k", self.control)]

    def insert(self, *tokens):
        samples = self.background.copy()
        clip = np.concatenate([decode_mulaw((ASSETS / (name + ".mul")).read_bytes()) for name in tokens]).astype(float)
        offset = 2 * SAMPLE_RATE
        samples[offset:offset + len(clip)] += clip * (.003 / rms(clip))
        return samples

    def grade(self, *tokens):
        return grade_suppressed_voice(self.insert(*tokens), self.controls, target="k", all_words=True)

    def test_quiet_control_and_legacy_schema(self):
        self.assertEqual(grade_suppressed_voice(self.background, self.controls, target="k", all_words=True)["result"], "PASS")
        old = prefix_evidence(self.insert("band_ku", "tens_24"))
        self.assertEqual(old.keys(), {"prefixes", "isolated_band_words"})
        self.assertFalse(old["prefixes"])

    def test_recognizable_band_and_wrong_frequency(self):
        for band, frequency in [("band_ku", "tens_24"), ("band_k", "tens_43")]:
            with self.subTest(band=band, frequency=frequency):
                result = self.grade(band, frequency)
                self.assertEqual(result["result"], "FAIL")
                self.assertTrue(any(p.get("frequency_word") == frequency for p in result["observed"]["prefixes"]))

    def test_missing_band_or_frequency_stays_incomplete(self):
        for tokens in [("band_laser",), ("digit_4",), ("dir_behind",), ("tens_34", "dir_behind")]:
            with self.subTest(tokens=tokens):
                result = self.grade(*tokens)
                self.assertEqual(result["result"], "INCOMPLETE")
                self.assertTrue(result["observed"]["isolated_band_words"] or result["observed"]["isolated_other_words"])

    def test_partial_digital_freeze_and_cut_off_word(self):
        muted = self.background.copy()
        muted[SAMPLE_RATE:2 * SAMPLE_RATE] = .001
        frozen = grade_suppressed_voice(muted, self.controls, target="k", all_words=True)
        self.assertEqual(frozen["result"], "INCOMPLETE")
        self.assertIn("flat", frozen["incomplete"][0])
        for boundary in ("first", "last"):
            samples = self.background.copy()
            fragment = decode_mulaw((ASSETS / "band_k.mul").read_bytes()).astype(float) / 2**17
            count = round(.20 * SAMPLE_RATE)
            if boundary == "first":
                samples[:count] += fragment[-count:]
            else:
                samples[-count:] += fragment[:count]
            result = grade_suppressed_voice(samples, self.controls, target="k", all_words=True)
            self.assertNotEqual(result["result"], "PASS", (boundary, result))

    def test_loud_tone_and_two_separate_masking_events(self):
        muted = np.random.default_rng(7).normal(0, .0001, 12 * SAMPLE_RATE)
        clock = np.arange(SAMPLE_RATE) / SAMPLE_RATE
        muted[SAMPLE_RATE:2 * SAMPLE_RATE] += .05 * np.sin(2 * np.pi * 3120 * clock)
        tone_only = grade_suppressed_voice(muted, self.controls, target="k", all_words=True)
        self.assertEqual(tone_only["result"], "PASS", tone_only)
        start = 4 * SAMPLE_RATE
        muted[start:start + SAMPLE_RATE] += np.random.default_rng(23).normal(0, .02, SAMPLE_RATE)
        result = grade_suppressed_voice(muted, self.controls, target="k", all_words=True)
        self.assertEqual(result["result"], "INCOMPLETE", result)
        self.assertTrue(any(not p["detected"] for p in result["probes"]))


if __name__ == "__main__":
    unittest.main()
