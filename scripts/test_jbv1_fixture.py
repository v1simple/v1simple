"""Explicit model authority and independent app-return gates; no devices."""
from copy import deepcopy
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

from behavior_state import Incomplete
import jbv1
import jbv1_fixture as fixture
from test_jbv1_quiet import ORIGINAL


class FixtureTests(unittest.TestCase):
    def test_raw_and_canonical_copies_are_independent_of_the_original_host_path(self):
        for suite in ("jbv1-background", "jbv1-alerts", "jbv1-live-interruption", "jbv1-dut-reset", "jbv1-multiple-alerts"):
            with self.subTest(suite=suite), TemporaryDirectory() as raw:
                directory=Path(raw)
                path=directory/"model.json";path.write_text(json.dumps({"original_model":ORIGINAL}))
                runner=SimpleNamespace(directory=directory,plan={},args=SimpleNamespace(detector_model=str(path)))
                supplied=fixture.copy_model(runner,suite)
                path.unlink()
                self.assertEqual(supplied["model"],ORIGINAL)
                self.assertEqual(fixture.admit_model_copy(directory,suite,ORIGINAL),ORIGINAL)
                for cause in ("copied_input_path","selected_model_path","model"):
                    with self.subTest(cause=cause):
                        model=deepcopy(ORIGINAL)
                        if cause=="model":model["mode"]=119
                        else:
                            copied=directory/supplied["source"][cause]
                            before=copied.read_bytes();copied.write_bytes(before+b" ")
                        with self.assertRaises(Incomplete):fixture.admit_model_copy(directory,suite,model)
                        if cause!="model":copied.write_bytes(before)

    def test_changed_or_unselected_model_is_refused_before_any_model_copy(self):
        with TemporaryDirectory() as raw:
            directory=Path(raw);path=directory/"input.json";path.write_text(json.dumps(ORIGINAL))
            runner=SimpleNamespace(directory=directory,plan={},args=SimpleNamespace(detector_model=str(path),detector_model_sha256="0"*64))
            with self.assertRaises(Incomplete):fixture.copy_model(runner,"jbv1-background")
            self.assertEqual(sorted(p.name for p in directory.iterdir()),["input.json"])


class SharedReturnGuardTests(unittest.TestCase):
    def test_unknown_source_or_startup_cannot_stop_app_but_timeout_restore_remains_independent(self):
        for name,value in (("jbv1-dark-display-startup.json",{"state":"unverified"}),
                           ("jbv1-dark-display-recovery.json",{"schema":1,"source_started":True,"restoration":"required"}),
                           ("jbv1-background-recovery.json",{"schema":1,"restoration":"required"}),
                           ("jbv1-alerts-recovery.json",{"schema":1,"source_started":True,"restoration":"required"}),
                           ("jbv1-live-interruption-startup.json",{"state":"unverified"}),
                           ("jbv1-dut-reset-startup.json",{"state":"unverified"}),
                           ("jbv1-multiple-alerts-recovery.json",{"schema":1,"source_started":True,"restoration":"required"})):
            with self.subTest(owner=name),TemporaryDirectory() as raw:
                directory=Path(raw);runner=SimpleNamespace(directory=directory,expected={"git":"fixture","image":"fixture"})
                value={**value,"identity":jbv1._identity(runner.expected)}
                (directory/name).write_text(json.dumps(value))
                (directory/jbv1.RECOVERY_FILE).write_text(json.dumps({"schema":1,"identity":jbv1._identity(runner.expected),
                    "package":jbv1.PACKAGE,"baseline":{"connected":False,"foreground_activity":jbv1.PACKAGE+"/.MainActivity"},"settings_intents":[]}))
                (directory/jbv1.AWAKE_FILE).write_text("{}")
                with patch("android.AndroidDevice.select") as selected,patch.object(jbv1,"_restore_awake") as awake:
                    with self.assertRaises(Incomplete):jbv1.restore_android(runner)
                    selected.assert_not_called();awake.assert_called_once()

    def test_latest_owned_live_process_guard_refuses_unrelated_running_pid(self):
        import jbv1_live_interruption as live
        with TemporaryDirectory() as raw:
            directory=Path(raw);runner=SimpleNamespace(directory=directory,expected={"git":"fixture","image":"fixture"})
            owner={"identity":jbv1._identity(runner.expected),"restoration":"verified","boot_id":"b","serial":"fixture","adb":"adb",
                "observer_apk_sha256":"a"*64,"original_pid":100,"new_pid":101,"stop_verified":True,
                "inputs":[{"kind":"stop_live"},{"kind":"launch_after_new_warning"}]}
            (directory/live.OWNER).write_text(json.dumps(owner))
            (directory/live.STARTUP).write_text(json.dumps({"state":"Main_and_process_verified"}))
            device=SimpleNamespace(process_state=Mock(return_value={"boot_id":"b","pid":102,"returncode":0,"stdout":"102\n","stderr":""}))
            with patch("android.AndroidDevice.select",return_value=device):
                with self.assertRaises(Incomplete):live.assert_restored(runner)
