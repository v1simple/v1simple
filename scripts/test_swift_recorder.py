"""Regression tests for Swift capture after moving a checkout."""
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
import swift_recorder


class SwiftRecorderCacheTests(unittest.TestCase):
    def test_move_and_toolchain_change_select_fresh_caches(self):
        with tempfile.TemporaryDirectory() as temp, patch.dict(os.environ, {}, clear=True):
            base = Path(temp).resolve()
            old = base / "old"
            old_camera = old / "scripts/bench/camera_recorder.swift"
            old_camera.parent.mkdir(parents=True)
            old_camera.touch()
            with patch.object(swift_recorder, "_toolchain", return_value=("Swift A",)) as toolchain:
                old_cache = Path(swift_recorder.recorder_command("/usr/bin/swift", old_camera)[2])
                (old_cache / "old-CoreAudio.pcm").touch()
                new = old.rename(base / "new")
                camera = new / old_camera.relative_to(old)
                alias = base / "alias"
                alias.symlink_to(new, target_is_directory=True)
                new_cache = Path(swift_recorder.recorder_command("/usr/bin/swift", camera)[2])
                self.assertEqual(new_cache, Path(swift_recorder.recorder_command(
                    "/usr/bin/swift", alias / camera.relative_to(new))[2]))
                self.assertNotEqual(new_cache.name, old_cache.name)
                self.assertEqual(list(new_cache.iterdir()), [])
                self.assertTrue((new / old_cache.relative_to(old) / "old-CoreAudio.pcm").is_file())
                toolchain.return_value = ("Swift B",)
                self.assertNotEqual(swift_recorder.recorder_command("/usr/bin/swift", camera)[2], str(new_cache))

    def test_run_override_keeps_recorder_caches_separate(self):
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp).resolve()
            override = base / "override"
            script_dir = base / "checkout/scripts/bench"
            with (patch.dict(os.environ, {"BENCH_SWIFT_MODULE_CACHE": str(override)}),
                  patch.object(swift_recorder, "_toolchain", return_value=("Swift A",))):
                cam = Path(swift_recorder.recorder_command("/usr/bin/swift", script_dir / "camera.swift")[2])
                audio = Path(swift_recorder.recorder_command("/usr/bin/swift", script_dir / "audio.swift")[2])
            self.assertEqual(cam.parents[1], override.resolve())
            self.assertEqual(audio.parents[1], override.resolve())
            self.assertNotEqual(cam, audio)


if __name__ == "__main__":
    unittest.main()
