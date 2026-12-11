"""Offline admission uses original packet bytes, USB receipts and one native-clock WAV."""
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
import wave

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
import behavior_audio_runner as audio
import behavior_k_volume as subject
from behavior_state import Incomplete, RecoveryJournal
from test_behavior_audio_runner import capture_replies, fixture, native_recording_receipt, notification, packet, save
from test_behavior_state import profiles, snapshot, USB_IDENTITY


def ns(seconds):
    return 100_000_000_000 + round(seconds * 1e9)


def write_trace(base):
    events = []
    resolved = {"schemaVersion": 2, "origin": "external_input", "samples": []}
    idle4 = packet(bytes.fromhex("AAD8EA310938380000000C0C40"))
    events.extend([{"state": "session_transport", "active": True}, {"state": "advertising_state",
                   "displaySubscribed": True, "hostMonotonicNs": ns(4)},
                   {"state": "detector_command", "accepted": True, "alertDataRequested": True,
                    "commandID": 65, "commandHex": "AADAE64101ACAB", "hostMonotonicNs": ns(4), "transportGeneration": 7},
                   notification(idle4, ns(4.1), 1), *capture_replies(4, ns(4.2))])
    for index, source in enumerate(subject.k_volume_input()["samples"]):
        live, volume = bool(source["alerts"]), source["detectorVolume"]["main"]
        offset = source["offsetSeconds"]
        if offset in (0, 14, 32):
            events.append({"state": "detector_volume", "mainVolume": volume, "muteVolume": 0, "replaySecond": int(offset)})
        alerts = [{**source["alerts"][0], "band": "k", "junk": False, "bandMask": 4,
                   "directionMask": 32}] if live else []
        sample = {"sourceIndex": index, "offsetSeconds": offset, "phase": "external_" + str(source["phaseIndex"]),
                  "muted": False, "alerts": alerts, "detectorVolume": source["detectorVolume"]}
        resolved["samples"].append(sample)
        table = packet(bytes.fromhex("AAD8EA4308") + (bytes.fromhex("115E56B3002480") if live else bytes(7)))
        planes = bytes.fromhex("06063F2424") if live else bytes.fromhex("3838000000")
        display = packet(bytes.fromhex("AAD8EA3109") + planes + bytes([12, 12, volume << 4]))
        expected = {"phase": sample["phase"], "alerts": [{**r, "bars": 6} for r in alerts],
                    "mainVolume": volume, "muteVolume": 0, "muted": False, "displayOn": True,
                    "arrowBlink": False, "bandBlink": False}
        events.append({"state": "stimulus_requested", "stimulusSequence": index + 1, "sourceIndex": index,
                       "requestedHostMonotonicNs": ns(8 + offset), "replayOffsetSeconds": offset,
                       "expected": expected, "notifications": [
                           {"ordinal": 0, "kind": "alert_row", "channel": "display_short", "bytesHex": table.hex(),
                            "alertRowCount": int(live), "alertRowIndex": int(live)},
                           {"ordinal": 1, "kind": "display_frame", "channel": "display_short", "bytesHex": display.hex()}]})
        for j, raw in enumerate((table, display)):
            events.append(notification(raw, ns(8 + offset) + j + 1, 9 + 2 * index + j,
                                       stimulusSequence=index + 1, emissionOrdinal=j))
    events += [notification(packet(bytes.fromhex("AAD8EA4308") + bytes(7)), ns(58), 320),
               notification(idle4, ns(58.001), 321), {"state": "complete"}]
    save(base / "replay/replay_scenario.json", resolved)
    raw = (base / "replay/replay_scenario.json").read_bytes()
    digest = hashlib.sha256(raw).hexdigest()
    events[:0] = [{"state": "scenario_resolved", "sha256": digest, "byteCount": len(raw), "sampleCount": 150,
                   "origin": "external_input"}, {"state": "configured", "scenarioSha256": digest, "totalSamples": 150,
                   "scenarioOrigin": "external_input", "blinkProfile": "steady"}]
    latest = ns(3.8)
    for event in events:
        latest = max(latest, event.get("hostMonotonicNs", 0), event.get("requestedHostMonotonicNs", 0))
        event["observerHostMonotonicNs"] = latest
    return events


def save_events(base, events):
    save(base / "replay/behavior_replay_result.json", {"events": events, "lifecycle_completed": True, "complete_count": 1})
    lines = ["paused", "reqStartAlertData — alert table enabled"]
    lines.extend("V1REPLAY_EVENT " + json.dumps({k: v for k, v in row.items() if k != "observerHostMonotonicNs"})
                 for row in events)
    (base / "replay/v1replay.log").write_text("\n".join(lines) + "\n")


class ContinuousKGrade(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temporary.cleanup)
        cls.path = Path(cls.temporary.name)
        cls.cases = audio.cases_at_level("k-volume", 50)
        base, cls.proof, _, cls.identity = fixture(cls.path, cls.cases[0])
        cls.base = cls.path / "audio-k-volume"
        base.rename(cls.base)
        cls.device = "Antlion test microphone"
        cls.events = write_trace(cls.base)
        cls.proof.pop("case")
        cls.proof.update(schema=3, cases=list(cls.cases), usb_identity=USB_IDENTITY[:],
                         microphone_device=cls.device, post_phrase_policy=audio.POST_PHRASE_POLICY,
                         microphone_ready_ns=ns(.1),
                         idle={"idle_started_ns": ns(4.5), "release_before_ns": ns(7.6),
                               "release_after_ns": ns(7.8), "capture_replies":audio.accepted_capture_replies(cls.events, 4)},
                         tail={"clear_accepted_ns": ns(58), "idle_accepted_ns": ns(58.001),
                               "observed_until_ns": ns(66.01), "later_accepted_notifications": 0})
        save(cls.base / "replay/audio-input.json", subject.k_volume_input())
        baseline = snapshot()
        baseline["backup"]["voiceVolume"] = 50
        RecoveryJournal.create(cls.path, {**cls.identity, "mode": "maintenance"}, baseline, profiles(), USB_IDENTITY)
        boot = cls.proof["normal_before"]["boot"]
        save(cls.path / f"replay-target-{boot}.json", cls.proof["target_capture"])
        save(cls.path / "result.json", {"restoration": "verified"})
        status = json.dumps({"ok": True, **cls.proof["normal_before"]})
        cls.usb = [json.dumps({"host_monotonic_ns": ns(t), "bytes_hex": f"@V1USB1 {n} {status}\n".encode().hex()})
                   for n, t in enumerate((1, 67))]
        cls.rate = audio.SAMPLE_RATE
        cls.clips = audio.reference_clips(audio.ASSETS, "k")[0]
        cls.phrase = np.concatenate(cls.clips) * .3
        cls.pcm = np.round(np.random.default_rng(112).normal(0, 3, 68 * cls.rate)).astype(np.int16)
        for second in (13, 49):
            start = second * cls.rate
            cls.pcm[start:start + len(cls.phrase)] += cls.phrase.astype(np.int16)
        # Add a real nonverbal tone during the muted interval.
        t = np.arange(cls.rate // 5) / cls.rate
        cls.pcm[32 * cls.rate:32 * cls.rate + len(t)] += np.round(600*np.sin(2*np.pi*660*t)).astype(np.int16)
        cls.plan = {"capture_completed": True, "identity": cls.identity, "suite": "k-volume", "audio_case_set": "k-volume",
                    "audio_level_policy": "saved_capped_at_50", "noise_baseline_policy": audio.NOISE_BASELINE_POLICY,
                    "post_phrase_policy": audio.POST_PHRASE_POLICY, "detector_mute_criterion": audio.DETECTOR_MUTE_CRITERION,
                    "audio_session": {"kind": subject.K_VOLUME_SESSION, "bundle_file": subject.BUNDLE, "completed": True},
                    "audio": [{"label": c["label"], "bundle_file": subject.BUNDLE, "completed": True,
                               "noise_baseline_policy": audio.NOISE_BASELINE_POLICY,
                               "post_phrase_policy": audio.POST_PHRASE_POLICY} for c in cls.cases]}
        cls.write_wav(cls.pcm)

    @classmethod
    def write_wav(cls, pcm):
        wav = cls.base / "microphone/microphone.wav"
        with wave.open(str(wav), "wb") as stream:
            stream.setnchannels(1)
            stream.setsampwidth(2)
            stream.setframerate(cls.rate)
            stream.writeframes(pcm.astype("<i2").tobytes())
        native_recording_receipt(cls.base, ns, seconds=68, device=cls.device)
        for filename, patch_ in (("capture.json", {"ready_host_ns": ns(.1)}),
                                 ("intent.json", {"noise_baseline_policy": audio.NOISE_BASELINE_POLICY})):
            path = cls.base / "microphone" / filename
            save(path, {**json.loads(path.read_bytes()), **patch_})
        cls.proof["noise_calibration"] = audio.fixed_noise_calibration(audio.read_recording(wav))

    def setUp(self):
        save_events(self.base, self.events)
        (self.path / "usb-test.ndjson").write_text("\n".join(self.usb))
        self.seal()

    def seal(self, proof=None):
        proof = deepcopy(proof or self.proof)
        proof["artifacts"] = {name: audio.file_sha(self.base / name) for name in audio.ARTIFACTS}
        save(self.base / "phase.json", proof)
        for item in [self.plan["audio_session"], *self.plan["audio"]]:
            item["bundle_sha256"] = audio.file_sha(self.base / "phase.json")
        save(self.path / "observations.json", self.plan)

    def admit(self):
        return subject.load_continuous_cases(self.path, self.plan, self.cases)

    def test_continuous_positive_muted_office_noise_positive_from_one_wav(self):
        admitted = self.admit()
        controls = []
        for name in ("before", "recovery"):
            p, pcm, clips, delivery, _ = admitted[name]
            measured = audio.audible_case(p, pcm, clips, delivery)
            self.assertEqual(measured["result"], "PASS", (name, measured.get("incomplete"), measured.get("failures")))
            controls.append(((p, pcm, delivery), measured))
        p, pcm, _, delivery, _ = admitted["detector_zero"]
        grade = audio.muted_case((p, pcm, delivery), controls, speech_suppression=True)
        self.assertEqual(grade["result"], "PASS", grade.get("incomplete"))
        start = 34 * self.rate
        pcm[start:start + len(self.phrase)] += self.phrase / 32768
        self.assertEqual(audio.muted_case((p, pcm, delivery), controls, speech_suppression=True)["result"], "FAIL")

    def test_six_rows_from_independent_optical_pixels_and_one_wav(self):
        from test_behavior_encounter import Frames
        from test_read_replay_fields import ReadReplayFieldsTest
        live = ReadReplayFieldsTest.radar_frame()
        live[420:440, 1060:1180] = (240, 240, 240)
        idle = np.zeros_like(live)
        idle[188:278, 240:312] = live[188:278, 240:312]
        idle[309:317, 500:800] = (240, 100, 40)
        idle[420:440, 1060:1180] = (240, 240, 240)

        class RecordedPixels:
            registration = Frames.registration
            manifest = {"capture_id": "fixture"}
            host = [ns(i / 200) for i in range(68 * 200)]
            rows = [{"frame_seq": i} for i in range(len(host))]

            def decoded_samples(self, start, end):
                # Sample five independently timed native frames from this
                # known timeline. The production code reads all display pixels.
                result = []
                for t in np.linspace(start, end, 5):
                    index = round((t - ns(0)) / 5_000_000)
                    seconds = index / 200
                    active = any(l <= seconds < r for l, r in ((12, 22), (30, 40), (48, 58)))
                    result.append({"host_monotonic_ns": self.host[index], "video_pts_seconds": seconds,
                                   "rgb": live if active else idle})
                return result

        with patch.object(audio, "RecordedFrames", return_value=RecordedPixels()), tempfile.TemporaryDirectory() as output:
            rows = audio.analyze_audio_cases(self.path, output_directory=output, require_continuous=True)
            self.assertEqual([(r["check"], r["result"]) for r in rows], [(n, "PASS") for n in audio.audio_check_names("k-volume")])
            report = json.loads((Path(output) / "audio-result.json").read_text())
            self.assertEqual(report["checks"], rows)
            self.assertEqual(report["audio_session_kind"], subject.K_VOLUME_SESSION)
            microphones = [p["microphone"] for p in report["phases"].values()]
            self.assertEqual(len({m["path"] for m in microphones}), 1)
            self.assertEqual(len({tuple(m["sample_range"]) for m in microphones}), 3)

    def test_resealed_disconnect_subscription_restart_or_missing_checkpoint_cannot_pass(self):
        changes = [{"state": "session_transport", "active": False}, {"state": "advertising_state", "displaySubscribed": False},
                   {"state": "detector_command", "transportGeneration": 8}, {"state": "detector_volume", "mainVolume": 0}]
        at = next(i for i, e in enumerate(self.events) if e.get("stimulusSequence") == 55)
        for change in changes:
            with self.subTest(change=change):
                events = deepcopy(self.events)
                events.insert(at, {**change, "observerHostMonotonicNs": events[at]["observerHostMonotonicNs"]})
                save_events(self.base, events)
                self.seal()
                with self.assertRaises(Incomplete):
                    self.admit()

    def test_wrong_board_missing_usb_and_missing_wav_cannot_pass(self):
        self.seal({**self.proof, "usb_identity": ["serial_number", "wrong", *USB_IDENTITY[-2:]]})
        with self.assertRaisesRegex(Incomplete, "USB board"):
            self.admit()
        self.seal()
        (self.path / "usb-test.ndjson").write_text(self.usb[0])
        with self.assertRaisesRegex(Incomplete, "Original USB statuses"):
            self.admit()
        wav = self.base / "microphone/microphone.wav"
        moved = wav.with_suffix(".withheld")
        wav.rename(moved)
        try:
            with self.assertRaisesRegex(Incomplete, "artifact hash mismatch"):
                self.admit()
        finally:
            moved.rename(wav)

    def test_strict_analysis_rejects_legacy_and_missing_camera(self):
        with tempfile.TemporaryDirectory() as output:
            rows = audio.analyze_audio_cases(self.path, output_directory=output, require_continuous=True)
            self.assertEqual([r["result"] for r in rows if r["check"].endswith("_visual")], ["INCOMPLETE"]*3)
            self.assertEqual(next(r for r in rows if r["check"] == "audio_detector_zero")["result"], "INCOMPLETE")
        legacy = {k: v for k, v in self.plan.items() if k != "audio_session"}
        save(self.path / "observations.json", legacy)
        with tempfile.TemporaryDirectory() as output:
            rows = audio.analyze_audio_cases(self.path, output_directory=output, require_continuous=True)
            self.assertEqual([r["result"] for r in rows], ["INCOMPLETE"] * 6)

    def test_missing_start_log_or_wrong_accepted_volume_cannot_pass(self):
        for problem in ("start", "log", "volume", "clear", "extra_final_alert", "final_volume"):
            with self.subTest(problem=problem):
                events = deepcopy(self.events)
                if problem == "start":
                    events = [e for e in events if e["state"] != "detector_command"]
                elif problem in ("volume", "clear"):
                    live, ordinal = (67, 1) if problem == "volume" else (43, 0)
                    request = next(e for e in events if e["state"] == "stimulus_requested" and e["stimulusSequence"] == live)
                    accepted = next(e for e in events if e["state"] == "notification_accepted"
                                    and e.get("stimulusSequence") == live and e["emissionOrdinal"] == ordinal)
                    altered = bytearray(bytes.fromhex(accepted["payloadHex"])[:-2])
                    altered[-1] = 64 if ordinal else 1
                    raw = packet(altered)
                    accepted.update(payloadHex=raw.hex(), payloadSha256=hashlib.sha256(raw).hexdigest())
                    request["notifications"][ordinal]["bytesHex"] = raw.hex()
                elif problem == "extra_final_alert":
                    last = next(e for e in reversed(events) if e.get("stimulusSequence") == 150
                                and e.get("emissionOrdinal") == 0)
                    extra = notification(bytes.fromhex(last["payloadHex"]), ns(57.95), 319)
                    position = next(i for i, e in enumerate(events) if e.get("globalTxSequence") == 320)
                    events.insert(position, {**extra, "observerHostMonotonicNs": ns(57.95)})
                elif problem == "final_volume":
                    last = next(e for e in events if e.get("globalTxSequence") == 321)
                    raw = packet(bytes.fromhex(last["payloadHex"])[:-3] + bytes([0]))
                    last.update(payloadHex=raw.hex(), payloadSha256=hashlib.sha256(raw).hexdigest())
                save_events(self.base, events)
                if problem == "log":
                    with (self.base / "replay/v1replay.log").open("a") as wire:
                        wire.write('V1REPLAY_EVENT {"state":"session_transport","active":false}\n')
                self.seal()
                with self.assertRaises(Incomplete):
                    self.admit()


class OpticalEvidence(unittest.TestCase):
    def setUp(self):
        activity = dict(frequency_vertical=10, main_bars=0, card0=0, card1=0, arrows=0)
        self.reference = {"activity": activity, "grid": np.ones(120)}
        row = {"guards": {"counter": 150, "status": 150}, "frequency_grid": [1]*120,
               "activity": activity, "frequency": None, "band": None, "primary_frequency": None}
        self.before = [{**row, "frame_seq": i} for i in (1, 2, 3)]
        self.live = [{**row, "frame_seq": i, "frequency": "24.150", "band": "k",
                      "primary_frequency": "24.150"} for i in (11, 12, 13)]
        self.after = [{**row, "frame_seq": i} for i in (21, 22, 23)]

    def grade(self):
        return tuple(r["result"] for r in subject.grade_optical_states(
            self.before, self.live, self.after, self.reference, muted=True))

    def test_requires_fresh_visible_k_with_idle_on_both_sides(self):
        self.assertEqual(self.grade(), ("PASS", "PASS", "PASS"))
        self.before = []
        self.assertEqual(self.grade()[0], "INCOMPLETE")
        self.after[1].update(primary_frequency="24.150", frequency="24.150", band="k")
        self.assertEqual(self.grade()[2], "INCOMPLETE")
        self.live[0]["band"] = None
        self.assertEqual(self.grade()[1], "INCOMPLETE")

    def test_k_must_be_visible_within_the_actual_spoken_phrase(self):
        rows = [{**r, "host_monotonic_ns": i} for i, r in enumerate(self.live, 10)]
        self.assertEqual(subject.grade_speech_overlap(rows, [9, 13])["result"], "PASS")
        self.assertEqual(subject.grade_speech_overlap(rows, [13, 22])["result"], "INCOMPLETE")
        self.assertEqual(subject.grade_speech_overlap(rows[:2], [9, 13])["result"], "INCOMPLETE")

    def test_stale_reused_or_wrong_pixels_do_not_pass(self):
        self.before = deepcopy(self.live)
        with self.assertRaisesRegex(Incomplete, "Stale"):
            self.grade()
        self.before = []
        for row in self.live:
            row["band"] = "ka"
        self.assertEqual(self.grade()[1], "FAIL")


if __name__ == "__main__":
    unittest.main()
