#!/usr/bin/env python3
"""First-word camera evidence from recorded encounters."""
from pathlib import Path
import sys
import unittest

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "scripts/bench"))
import behavior_encounter as encounter
import test_read_replay_fields as reader_fixtures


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
