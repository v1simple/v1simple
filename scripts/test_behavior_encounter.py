"""Portable optical controls for the supported encounter analysis owner."""
from pathlib import Path
import sys
import unittest

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
import behavior_encounter as subject
import test_read_replay_fields as reader_fixtures


class Frames:
    registration = {"result": "PASS", "transform": {"kind": "dynamic_similarity",
        "crop_fractions": [.13584776, .18375252, .81380837, .59470611]}}
    manifest = {"capture_id": "fixture"}

    def __init__(self, first=6, *, omitted=None, wrong=False, hidden_direction=False):
        self.images = []
        self.ids = []
        image = reader_fixtures.ReadReplayFieldsTest.radar_frame()
        image[420:440,1060:1180] = (240,240,240)
        if wrong:
            image = image.copy()
            image[335:375, 335:390] = 0
            image[405:445, 335:390] = (240, 240, 240)
        if hidden_direction:
            image = image.copy()
            image[182:419, 995:1188] = 0
        for i in range(15):
            if i == omitted:
                continue
            self.images.append(image if i >= first else np.zeros_like(image))
            self.ids.append(i)

    def native_observations(self, start, end, observe, *, allow_missing=False):
        assert allow_missing
        return [{"host_monotonic_ns": 990_000_000 + i * 5_000_000,
                 "video_pts_seconds": i / 200,
                 "frame_seq": 100 + i,
                 "source_frame": {"frame_seq": 100 + i, "video_pts_value": i,
                                  "video_pts_timescale": 200},
                 **observe(image, self.registration)} for i, image in zip(self.ids, self.images)]


def analyze(frames):
    expected = {"alerts": [{"priority": True, "band": "k", "frequencyMHz": 24150,
                           "direction": "FRONT"}], "bogeyCounterChar": "3"}
    replay = {"events": [
        {"state": "stimulus_requested", "stimulusSequence": 1,
         "requestedHostMonotonicNs": 1_000_000_000, "expected": expected,
         "notifications": [{"bytesHex": "AA00AB"}]},
        {"state": "notification_accepted", "stimulusSequence": 1,
         "hostMonotonicNs": 1_000_500_000, "payloadHex": "AA00AB"}]}
    proof = {"identity": {"git": "fixture", "image": "fixture"}, "normal_before": {"boot": 7}}
    delivery = {"phase_intervals": [{"request_start_ns": 1_000_000_000, "start_ns": 1_000_500_000}]}
    return subject.encounter_onset(frames, proof, delivery, replay=replay)


class EncounterTests(unittest.TestCase):
    def test_delayed_pixels_move_first_readable_bound_and_retain_exact_exposures(self):
        baseline = analyze(Frames())
        delayed = analyze(Frames(first=9))
        self.assertEqual(baseline["result"], "PASS")
        self.assertEqual(delayed["result"], "PASS")
        for field in ("band", "frequency", "complete_primary"):
            original = baseline["measurements"][field]
            moved = delayed["measurements"][field]
            self.assertEqual(original["request_to_readable_ms"], [15, 20])
            self.assertEqual(moved["request_to_readable_ms"], [30, 35])
            self.assertEqual(original["preceding_exposure"]["frame_seq"], 105)
            self.assertEqual(original["first_readable_exposure"]["frame_seq"], 106)
            self.assertEqual(original["accepted_table_to_readable_ms"], [14.5, 19.5])
        self.assertEqual(baseline["accepted_first_bundle"][0]["payloadHex"], "AA00AB")
        self.assertFalse(baseline["notification_acceptance_is_dut_ack"])

    def test_removed_decisive_source_exposure_widens_and_withdraws_precision(self):
        report = analyze(Frames(omitted=6))
        self.assertEqual(report["result"], "INCOMPLETE")
        frequency = report["measurements"]["frequency"]
        self.assertEqual(frequency["request_to_readable_ms"], [15, 25])
        self.assertEqual(frequency["first_readable_exposure"]["frame_seq"], 107)
        self.assertEqual(frequency["precision"], "widened_missing_exposure")
        self.assertEqual(report["missing_exposures"][0]["missing_source_frames"], 1)

    def test_correct_frequency_without_direction_cannot_claim_complete_primary(self):
        report = analyze(Frames(hidden_direction=True))
        self.assertEqual(report["measurements"]["frequency"]["result"], "PASS")
        self.assertEqual(report["measurements"]["complete_primary"]["result"], "INCOMPLETE")
        self.assertEqual(report["result"], "INCOMPLETE")

    def test_readable_wrong_band_fails_instead_of_becoming_missing_evidence(self):
        report = analyze(Frames(wrong=True))
        self.assertEqual(report["result"], "FAIL")
        self.assertEqual(report["measurements"]["band"]["wrong_readable_exposure"]["band"], "x")

    def test_isolated_wrong_reading_cannot_turn_missing_response_into_failure(self):
        rows=Frames(first=99).native_observations(0,1,subject.observe_primary,allow_missing=True)
        expected={"band":"k","frequency":"24.150","direction":"FRONT","counter":"3"}
        wrong={"band":"k","frequency":"34.780","direction":"FRONT","counter":"3",
               "guards":{"counter":1000,"status":1000}}
        rows[6].update(wrong)
        result=subject.grade_onset(rows,expected,1_000_000_000,1_000_500_000)
        self.assertEqual(result["measurements"]["frequency"]["result"],"INCOMPLETE")
        rows[7].update(wrong)
        rows[8].update(wrong)
        repeated=subject.grade_onset(rows,expected,1_000_000_000,1_000_500_000)
        self.assertEqual(repeated["measurements"]["frequency"]["result"],"FAIL")
        self.assertEqual(len(repeated["measurements"]["frequency"]["wrong_readable_exposures"]),3)
        rows[8]["frame_seq"]+=1
        rows[9:]=[{**row,"frame_seq":row["frame_seq"]+1} for row in rows[9:]]
        missing=subject.grade_onset(rows,expected,1_000_000_000,1_000_500_000)
        self.assertEqual(missing["measurements"]["frequency"]["result"],"INCOMPLETE")

    def test_missing_lower_exposure_is_not_exact_onset(self):
        report = analyze(Frames(first=0))
        self.assertEqual(report["result"], "INCOMPLETE")
        self.assertEqual(report["measurements"]["frequency"]["precision"], "no_lower_bound")
        self.assertIsNone(report["measurements"]["frequency"]["host_onset_bounds_ns"][0])

    def test_readable_text_without_visibility_guards_cannot_complete_onset(self):
        frames=Frames()
        for image in frames.images:
            image[420:453,1030:1205]=0
        report=analyze(frames)
        self.assertEqual(report["result"],"INCOMPLETE")
        self.assertEqual(report["measurements"]["complete_primary"]["result"],"INCOMPLETE")

    def test_source_identity_and_origins_are_checked(self):
        rows = Frames().native_observations(0, 1, subject.observe_primary, allow_missing=True)
        expected = {"band": "k", "frequency": "24.150", "direction": "FRONT", "counter": "3"}
        for bad in (list(reversed(rows)), [{**rows[0], "frame_seq": True}, *rows[1:]]):
            with self.assertRaises(subject.CaptureError):
                subject.grade_onset(bad, expected, 1_000_000_000, 1_000_500_000)
        with self.assertRaises(ValueError):
            subject.grade_onset(rows, expected, 1_000_000_000, 999_000_000)


class ClearTimingTests(unittest.TestCase):
    def rows(self, *, first_clear=6, omitted=None, black=False, stale_card=False):
        live = reader_fixtures.ReadReplayFieldsTest.radar_frame()
        live[420:440,1060:1180] = (240,240,240)
        idle = np.zeros_like(live)
        idle[188:278,240:312] = live[188:278,240:312]
        idle[309:317,500:800] = (240,100,40)
        idle[420:440,1060:1180] = (240,240,240)
        reference = [{"time_s":float(i),**subject.observe_frame(idle,Frames.registration)} for i in range(3)]
        clear_image = np.zeros_like(idle) if black else idle.copy()
        if stale_card:
            clear_image[383:405,460:600] = (240,240,240)
        rows = [{"host_monotonic_ns":990_000_000+i*5_000_000,"frame_seq":100+i,
                 "video_pts_seconds":i/200,"source_frame":{"frame_seq":100+i},
                 **subject.observe_frame(live if i<first_clear else clear_image,Frames.registration)}
                for i in range(15) if i != omitted]
        return rows,reference

    def grade(self, **changes):
        rows,reference=self.rows(**changes)
        return subject.grade_clear(rows,reference,table_clear_ns=1_000_000_000,idle_accepted_ns=1_000_500_000)

    def test_native_clear_uses_existing_absence_rule_and_separate_idle_acceptance(self):
        result=self.grade()
        self.assertEqual(result["result"],"PASS")
        self.assertEqual(result["host_clear_bounds_ns"],[1_015_000_000,1_020_000_000])
        self.assertEqual(result["idle_display_acceptance_to_clear_ms"],[14.5,19.5])
        self.assertEqual(result["last_present_exposure"]["frame_seq"],105)
        self.assertEqual(result["first_clear_exposure"]["frame_seq"],106)

    def test_missing_clear_exposure_cannot_retain_native_precision(self):
        result=self.grade(omitted=6)
        self.assertEqual(result["result"],"INCOMPLETE")
        self.assertEqual(result["host_clear_bounds_ns"],[1_015_000_000,1_025_000_000])
        self.assertEqual(result["precision"],"widened_missing_exposure")

    def test_dark_screen_or_extra_card_cannot_prove_clear(self):
        for changes in ({"black":True},{"stale_card":True}):
            with self.subTest(changes=changes):
                result=self.grade(**changes)
                self.assertEqual(result["result"],"INCOMPLETE")
                self.assertIn("no confirmed clear",result["reason"])


class SpeechLiveTests(unittest.TestCase):
    def frames(self, **changes):
        frames=Frames(first=0,**changes)
        for image in frames.images:
            image[188:278,240:312]=0
            image[203:227,282:290]=(240,100,40)
            image[235:259,282:290]=(240,100,40)
            image[420:440,1060:1180]=(240,240,240)
        return frames

    def grade(self, frames, bounds=(1_025_000_000,1_035_000_000), *, reference=None):
        if reference is None:
            reference = ClearTimingTests().rows()[1]
        proof={"case":{"band":"K","frequency":24150}}
        return subject.speech_live(frames,proof,bounds,idle_reference=reference)

    def test_camera_confirms_expected_primary_across_first_word_interval(self):
        result=self.grade(self.frames())
        self.assertEqual(result["result"],"PASS")
        self.assertEqual(result["source_frame_range"],[107,109])
        self.assertEqual(result["first_word_bounds_ns"],[1_025_000_000,1_035_000_000])

    def test_wrong_visible_or_unreadable_primary_remain_distinct(self):
        wrong=self.grade(self.frames(wrong=True))
        unreadable=self.grade(self.frames(hidden_direction=True))
        self.assertEqual(wrong["result"],"FAIL")
        self.assertEqual(unreadable["result"],"INCOMPLETE")

    def test_missing_exposure_inside_acoustic_uncertainty_is_incomplete(self):
        result=self.grade(self.frames(omitted=8))
        self.assertEqual(result["result"],"INCOMPLETE")
        self.assertIn("missing native exposure during the first-word interval",result["incomplete"])

    def test_visible_idle_at_first_word_is_a_failure_with_pixel_evidence(self):
        frames = self.frames()
        idle = np.zeros_like(frames.images[0])
        # Visible control pixels, but no readable counter digit or primary.
        idle[200:220, 250:270] = (240, 240, 240)
        idle[309:317, 500:800] = (240, 100, 40)
        idle[420:440, 1060:1180] = (240, 240, 240)
        observed = subject.observe_primary(idle, frames.registration)
        self.assertTrue(all(observed[field] is None for field in ("band", "frequency", "direction", "counter")))
        reference = [{"time_s": float(i), **subject.observe_frame(idle, frames.registration)} for i in range(3)]
        frames.images = [idle] * len(frames.ids)
        result = self.grade(frames, reference=reference)
        self.assertEqual(result["result"], "FAIL", result)
        self.assertTrue(any("visibly absent" in row["reason"] for row in result["failures"]))

    def test_black_exposures_cannot_claim_a_live_first_word(self):
        frames = self.frames()
        frames.images = [np.zeros_like(frames.images[0])] * len(frames.ids)
        self.assertEqual(self.grade(frames)["result"], "INCOMPLETE")

    def test_content_visible_before_request_cannot_establish_a_response(self):
        frames = self.frames()
        frames.images[0] = np.zeros_like(frames.images[0])
        rows = frames.native_observations(0, 1, subject.observe_primary, allow_missing=True)
        result = subject.grade_onset(rows, {"band": "k", "frequency": "24.150", "direction": "FRONT",
            "counter": "1"}, 1_000_000_000, 1_000_500_000)
        self.assertNotEqual(result["result"], "PASS", result)
        for measurement in result["measurements"].values():
            self.assertNotEqual(measurement["result"], "PASS", measurement)
            self.assertLess(measurement["host_onset_bounds_ns"][1], result["request_start_ns"])


if __name__ == "__main__":
    unittest.main()
