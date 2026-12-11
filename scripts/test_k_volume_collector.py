#!/usr/bin/env python3
"""Offline checks for the K recovery collector and its on-wire replay input."""
import csv
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
import wave

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts/bench"))
sys.path.insert(0, str(ROOT / "scripts"))
import behavior_audio_runner as audio
from k_volume_recipe import k_volume_input
from test_behavior_capture import Clock


class KVolumeCollectorTests(unittest.TestCase):
    def setUp(self):
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.runner = mock.Mock(directory=self.directory, plan={}, capture_finished=False,
                                expected={"git": "candidate", "image": "installed"})
        self.runner.args.suite = "k-volume"
        self.runner.args.microphone = "Antlion fixture"
        self.runner.args.real_v1_off = True
        self.runner.journal.value = {"baseline": {"backup": {"voiceVolume": 31}}, "replay_target": {}}
        self.runner.link.identity = ("serial_number", "fixture", 0x303A, 0x1001)

    def exercise_collector(self, *, interrupt=False):
        output = self.directory / "audio-k-volume"
        normal = {**self.runner.expected, "boot": 2, "mode": "normal", "persist": 0, "slot": 0, "enabled": False}
        self.runner.status.side_effect = [{"boot": 1}, normal, normal]
        self.runner.http.request.return_value = {}
        (self.directory / "replay-target-2.json").write_text("{}")
        configure = self.enterContext(mock.patch.object(audio, "configure", return_value={"audio": {}, "slots": {}}))
        mic_factory = self.enterContext(mock.patch.object(audio, "MicrophoneCapture"))
        microphone = mic_factory.return_value
        microphone.ready_ns = 1_000_000_000
        microphone.health_problem.return_value = ""

        def finish_microphone(complete):
            if not complete:
                return {"result": "INCOMPLETE"}
            # Synthetic recorder and transport artifacts exercise the real collector.
            # Their contents have no physical grading authority.
            for name in audio.ARTIFACTS:
                path = output / name
                path.parent.mkdir(exist_ok=True)
                path.write_bytes(b"{}")
            with wave.open(str(output / "microphone/microphone.wav"), "wb") as stream:
                stream.setparams((1, 2, audio.SAMPLE_RATE, 0, "NONE", ""))
                stream.writeframes(b"\x01\x00\xff\xff" * (2 * audio.SAMPLE_RATE))
            return {"result": "CAPTURED"}

        microphone.finish.side_effect = finish_microphone
        replay_factory = self.enterContext(mock.patch.object(audio, "ReplaySession"))
        replay = replay_factory.return_value
        replay.release_after_idle.return_value = {"idle_started_ns": 200}
        replay.hold_quiet.return_value = {"observed_until_ns": 300}
        replay.finish.return_value = {"lifecycle_completed": True}
        clock = Clock()
        self.enterContext(mock.patch.object(audio.time, "monotonic", side_effect=clock))
        self.enterContext(mock.patch.object(audio.time, "sleep", side_effect=clock.sleep))
        if interrupt:
            replay.wait_complete.side_effect = audio.Incomplete("interrupted connection")
            with self.assertRaisesRegex(audio.Incomplete, "interrupted connection"):
                audio.run_audio_cases(self.runner)
        else:
            audio.run_audio_cases(self.runner)

        configure.assert_called_once_with(self.runner, audio.cases_at_level("k-volume", 31)[0],
                                          limit_to_current=True)
        self.runner.mode.assert_called_once_with("normal")
        mic_factory.assert_called_once_with(output / "microphone", "Antlion fixture")
        microphone.start.assert_called_once_with(self.runner.pump, settled_baseline=True)
        microphone.finish.assert_called_once_with(not interrupt)
        replay_factory.assert_called_once_with(ROOT / "tools/v1replay/.build/v1replay", output / "replay",
                                              "audio", authored=k_volume_input(), detector_volume=4)
        replay.start.assert_called_once_with()
        if interrupt:
            self.assertIs(self.runner.replay, replay)  # Outer recovery owns the open process.
        else:
            replay.finish.assert_called_once_with(True)
            self.runner.observe_replay_target.assert_called_once_with()
        plan = json.loads((self.directory / "observations.json").read_text())
        self.assertEqual([item["label"] for item in plan["audio"]], ["before", "detector_zero", "recovery"])
        rows = [plan["audio_session"], *plan["audio"]]
        for row in rows:
            self.assertEqual(row["bundle_file"], "audio-k-volume/phase.json")
            self.assertIs(row["completed"], not interrupt)
        return rows, output / "phase.json"

    def test_one_boot_one_replay_one_wav_for_three_encounters(self):
        rows, path = self.exercise_collector()
        proof = json.loads(path.read_text())
        self.assertTrue(all(row["bundle_sha256"] == audio.file_sha(path) for row in rows))
        self.assertEqual(proof["cases"], list(audio.cases_at_level("k-volume", 31)))
        self.assertEqual(proof["usb_identity"], list(self.runner.link.identity))
        self.assertEqual(proof["normal_before"], proof["normal_after"])
        wav = "microphone/microphone.wav"
        self.assertEqual(proof["artifacts"][wav], audio.file_sha(path.parent / wav))

    def test_interruption_keeps_all_encounters_incomplete(self):
        rows, path = self.exercise_collector(interrupt=True)
        self.assertFalse(path.exists())
        self.assertFalse(any("bundle_sha256" in row for row in rows))

    def test_muted_or_newly_lowered_speaker_cannot_be_raised(self):
        self.runner.journal.value["baseline"]["backup"]["voiceVolume"] = 0
        with self.assertRaisesRegex(audio.Incomplete, "nonzero saved"):
            audio.run_audio_cases(self.runner)
        self.runner.mode.assert_not_called()
        for current_level in (0, 30):
            with self.subTest(current_level=current_level):
                self.runner.http.reset_mock()
                self.runner.http.request.return_value = {"voiceVolume": current_level}
                with self.assertRaisesRegex(audio.Incomplete, "cannot increase"):
                    audio.configure(self.runner, audio.cases_at_level("k-volume", 31)[0], limit_to_current=True)
                self.runner.http.request.assert_called_once_with("/api/audio/settings")
                self.runner.journal.audio_intent.assert_not_called()


@unittest.skipUnless(sys.platform == "darwin", "Native replay export requires the macOS Swift toolchain")
class KVolumePacketExportTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        root = ROOT / "tools/v1replay"
        cls.executable = root / ".build/v1replay"
        if not cls.executable.is_file() or any(p.stat().st_mtime_ns > cls.executable.stat().st_mtime_ns
                                               for p in (root / "Sources/v1replay").glob("*.swift")):
            subprocess.run([root / "scripts/build.sh"], check=True)

    def export(self, authored, *, volume="4,0", check=True):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "encounter.json"
            path.write_text(json.dumps(authored))
            return subprocess.run([self.executable, "export", path, "--volume", volume, "--format", "csv"],
                                  capture_output=True, text=True, check=check)

    def test_live_k_tables_and_volume_id31_on_preceding_clears(self):
        packets = list(csv.DictReader(io.StringIO(self.export(k_volume_input()).stdout)))
        phases = [(12, False, 4), (30, True, 4), (24, False, 0),
                  (30, True, 0), (24, False, 4), (30, True, 4)]
        expected = [(live, volume) for ticks, live, volume in phases for _ in range(ticks)]
        self.assertEqual(len(packets), len(expected) * 2)
        for index, (live, volume) in enumerate(expected):
            pair = packets[2 * index:2 * index + 2]
            self.assertTrue(all(int(row["index"]) == index and row["characteristic"] == "B2CE" for row in pair))
            table, display = [bytes.fromhex(row["packet_hex"]) for row in pair]
            for packet, packet_id in ((table, 0x43), (display, 0x31)):
                self.assertEqual(packet[:4], bytes([0xAA, 0xD8, 0xEA, packet_id]))
                self.assertEqual(packet[-2:], bytes([sum(packet[:-2]) % 256, 0xAB]))
            self.assertEqual(display[12], volume << 4)
            self.assertEqual(table[5], 0x11 if live else 0)
            if live:
                self.assertEqual(int.from_bytes(table[6:8], "big"), 24150)

    def test_missing_checkpoint_preserves_launch_volume_and_invalid_checkpoint_is_rejected(self):
        sample = {"offsetSeconds": 0, "strength": 6, "direction": "FRONT"}
        authored = {"band": "K", "frequencyMHz": 24150, "samples": [sample]}
        rows = list(csv.DictReader(io.StringIO(self.export(authored, volume="6,2").stdout)))
        self.assertEqual(bytes.fromhex(rows[-1]["packet_hex"])[12], 0x62)
        for invalid in (None, {}, {"main": 10, "muted": 0}, {"main": 0, "muted": -1}, {"main": True, "muted": 0}):
            with self.subTest(invalid=invalid):
                sample["detectorVolume"] = invalid
                self.assertEqual(self.export(authored, check=False).returncode, 2)


if __name__ == "__main__":
    unittest.main()
