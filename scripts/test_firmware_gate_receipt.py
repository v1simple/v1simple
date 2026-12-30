#!/usr/bin/env python3
"""Reject stale or mismatched firmware gate evidence without running CI or hardware."""
import copy
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import tempfile
import subprocess
import unittest
from unittest.mock import patch

import firmware_gate_receipt as gate
from check_tracked_source_state import tracked_source_is_clean
from test_prepare_release import TempReleaseRepo


class FirmwareGateReceiptTests(unittest.TestCase):
    def setUp(self):
        self.source = "a" * 40
        self.image = b"\xe9test\x00Firmware: 2.5.2\x00"
        self.digest = hashlib.sha256(self.image).hexdigest()
        self.receipt = {
            "schema": 1, "gate": "scripts/ci-test.sh", "result": "PASS",
            "source_sha": self.source, "version": "2.5.2",
            "firmware": {"sha256": self.digest, "size": len(self.image)},
            "completed_utc": datetime.now(timezone.utc).isoformat(),
        }

    def validate(self, receipt):
        return gate.validate_receipt(receipt, source_sha=self.source,
                                     firmware_sha256=self.digest, firmware_size=len(self.image))

    def test_matching_receipt_passes(self):
        self.assertEqual(self.validate(self.receipt), self.receipt)

    def test_missing_failed_stale_and_wrong_image_evidence_cannot_pass(self):
        faults = (
            {"schema": 2}, {"gate": "partial-tests"}, {"result": "FAIL"},
            {"source_sha": "b" * 40}, {"firmware": {"sha256": "f" * 64, "size": len(self.image)}},
            {"firmware": {"sha256": self.digest, "size": len(self.image) - 1}},
            {"version": "unknown"}, {"version": "0.0.0-dev"}, {"completed_utc": "2026-12-11T00:00:00"},
            {"completed_utc": None},
        )
        for fault in faults:
            with self.subTest(fault=fault), self.assertRaises(ValueError):
                self.validate({**self.receipt, **fault})
        for field in self.receipt:
            incomplete = copy.deepcopy(self.receipt)
            del incomplete[field]
            with self.subTest(missing=field), self.assertRaises(ValueError):
                self.validate(incomplete)

    def test_successful_writer_hashes_actual_bytes(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            firmware = root / "firmware.bin"
            firmware.write_bytes(self.image)
            output = root / "gate.json"
            with patch.object(gate, "clean_source_sha", return_value=self.source):
                gate.write_receipt(root, firmware, output, self.source)
            self.assertEqual(self.validate(json.loads(output.read_text()))["firmware"]["sha256"], self.digest)
            self.assertFalse(output.with_suffix(".json.tmp").exists())

    def test_changed_source_and_ambiguous_version_never_publish_a_pass(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            firmware = root / "firmware.bin"
            output = root / "gate.json"
            firmware.write_bytes(self.image)
            with patch.object(gate, "clean_source_sha", return_value="b" * 40):
                with self.assertRaisesRegex(ValueError, "source changed"):
                    gate.write_receipt(root, firmware, output, self.source)
            self.assertFalse(output.exists())
            firmware.write_bytes(self.image * 2)
            with patch.object(gate, "clean_source_sha", return_value=self.source):
                with self.assertRaisesRegex(ValueError, "one boot version"):
                    gate.write_receipt(root, firmware, output, self.source)
            self.assertFalse(output.exists())

    def test_untagged_image_skips_only_the_release_receipt(self):
        with tempfile.TemporaryDirectory() as directory, patch.object(gate, "clean_source_sha", return_value=self.source):
            root = Path(directory)
            firmware, output = root / "firmware.bin", root / "gate.json"
            output.write_text("stale receipt")
            firmware.write_bytes(b"Firmware: 0.0.0-dev\x00")
            self.assertIsNone(gate.write_receipt(root, firmware, output, self.source))
            self.assertFalse(output.exists())
            for image in (b"missing", firmware.read_bytes() * 2, b"Firmware: unknown\x00"):
                firmware.write_bytes(image)
                with self.subTest(image=image), self.assertRaises(ValueError):
                    gate.write_receipt(root, firmware, output, self.source)
                self.assertFalse(output.exists())

    def test_selected_release_must_match_single_stable_boot_record(self):
        with tempfile.TemporaryDirectory() as directory, patch.object(gate, "clean_source_sha", return_value=self.source):
            root = Path(directory)
            firmware, output = root / "firmware.bin", root / "gate.json"
            for boot, expected in (("0.0.0-dev", "2.5.2"), ("0.0.0-dev", "0.0.0-dev"), ("2.5.1", "2.5.2")):
                firmware.write_bytes(f"Firmware: {boot}\x00".encode("ascii"))
                with self.subTest(boot=boot, expected=expected), self.assertRaises(ValueError):
                    gate.write_receipt(root, firmware, output, self.source, expected_version=expected)
                self.assertFalse(output.exists())
            firmware.write_bytes(self.image)
            receipt = gate.write_receipt(root, firmware, output, self.source, expected_version="2.5.2")
            self.assertEqual(self.validate(receipt), json.loads(output.read_text()))

    def test_only_tracked_edits_in_the_project_or_its_submodules_invalidate_source(self):
        parent, child = TempReleaseRepo(), TempReleaseRepo()
        self.addCleanup(parent.close)
        self.addCleanup(child.close)
        child.commit_all("dependency")
        parent.git("-c", "protocol.file.allow=always", "submodule", "add", "-q", str(child.root), "dependency")
        (parent.root / ".gitignore").write_text("ignored.txt\n")
        parent.commit_all("baseline")
        self.assertTrue(tracked_source_is_clean(parent.root))
        for path in ("untracked.txt", "ignored.txt", "dependency/generated.txt"):
            (parent.root / path).write_text("output")
            self.assertTrue(tracked_source_is_clean(parent.root))
        parent.write_version("2.0.0")
        self.assertFalse(tracked_source_is_clean(parent.root))
        parent.git("add", "include/config.h")
        self.assertFalse(tracked_source_is_clean(parent.root))
        parent.git("restore", "--staged", "--worktree", "include/config.h")
        self.assertTrue(tracked_source_is_clean(parent.root))
        (parent.root / "dependency/include/config.h").write_text("modified")
        self.assertFalse(tracked_source_is_clean(parent.root))

    def test_only_firmware_qualification_invalidates_receipts(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            scripts = root / "scripts"
            scripts.mkdir()
            (scripts / "ci-test.sh").write_bytes(Path(__file__).with_name("ci-test.sh").read_bytes())
            (scripts / "check_tracked_source_state.py").write_text("raise SystemExit(1)\n")
            artifacts = root / ".artifacts"
            artifacts.mkdir()
            for name in ("ci-gate-passed.sha", "firmware-gate.json"):
                (artifacts / name).write_text("old successful receipt")
            # Fail the first command of each tools-only run in this isolated directory.
            for program in ("ruff", "python3"):
                stub = root / program
                stub.write_text('#!/bin/sh\nexit 23\n')
                stub.chmod(0o755)
            for args, expected in ((["--release-tools"], 23), (["--bench-tools"], 23),
                                   (["--bench-tools", "--release-tools"], 2), ([], 2)):
                result = subprocess.run(["/bin/bash", str(scripts / "ci-test.sh"), *args],
                                        env={"PATH": f"{root}:/usr/bin:/bin", "PLATFORMIO_RUN_JOBS": "invalid"},
                                        capture_output=True, text=True)
                self.assertEqual(result.returncode, expected, result.stderr)
                if args:
                    for name in ("ci-gate-passed.sha", "firmware-gate.json"):
                        self.assertEqual((artifacts / name).read_text(), "old successful receipt")
            self.assertFalse((artifacts / "ci-gate-passed.sha").exists())
            self.assertFalse((artifacts / "firmware-gate.json").exists())

    def test_ci_invalidates_receipts_before_running_steps(self):
        text = Path(__file__).with_name("ci-test.sh").read_text()
        invalidate = text.index('rm -f "$ROOT_DIR/.artifacts/ci-gate-passed.sha"')
        self.assertLess(invalidate, text.index('if python3 scripts/check_tracked_source_state.py'))
        publish = text.index('python3 scripts/firmware_gate_receipt.py')
        self.assertGreater(publish, text.index('python3 scripts/test_http_transfer_lifecycle.py'))
        self.assertIn('QUALIFICATION_SHA="$(git rev-parse HEAD)"', text[:publish])
        self.assertIn('[[ -n "$QUALIFICATION_SHA" && "$(git rev-parse HEAD)" == "$QUALIFICATION_SHA" ]]', text[:publish])
        self.assertIn('"$QUALIFICATION_SHA" > "$ROOT_DIR/.artifacts/ci-gate-passed.sha"', text[publish:])


if __name__ == "__main__":
    unittest.main()
