"""Six-slot source/editor and preserving Runner tests; no device access."""

import base64
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
import xml.etree.ElementTree as ET

REPO = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(REPO / "scripts/bench"), str(REPO / "scripts")]
import jbv1_sweep_editor as editor
import jbv1_sweep_writes as subject
import jbv1_sweep_write_recipe as recipe
import jbv1
from jbv1_fixture import copy_model, admit_model_copy
from behavior_state import Incomplete
from test_jbv1_sweep_write_contract import MODEL, make_case, payload
from test_jbv1_controls import command
from test_jbv1_programming_contract import observation, accepted_reply, queued_reply
from test_jbv1_sweep_contract import response, native
from test_behavior_capture import idle_event


def fixture_copies(root):
    source = root / "explicit-original-six.json"
    source.write_text(json.dumps(MODEL))
    runner = SimpleNamespace(directory=root, plan={}, args=SimpleNamespace(
        detector_model=str(source), detector_model_sha256=hashlib.sha256(source.read_bytes()).hexdigest()))
    return copy_model(runner, "jbv1-sweep-writes", loader=recipe.load_detector_model)


class SharedFixtureTests(unittest.TestCase):
    def test_six_slot_loader_is_explicit_and_standard_two_slot_scope_stays_strict(self):
        with TemporaryDirectory() as directory:
            root = Path(directory)
            fixture_copies(root)
            self.assertEqual(admit_model_copy(root, "jbv1-sweep-writes", MODEL, loader=recipe.load_detector_model), MODEL)
            with self.assertRaises(Incomplete):
                admit_model_copy(root, "jbv1-sweep-writes", MODEL)
            two = deepcopy(MODEL)
            two["sweepDefinitions"] = two["sweepDefinitions"][:2]
            two.update(mainVolume=4, mutedVolume=0, savedMainVolume=4, savedMutedVolume=0)
            source = root / "explicit-two.json"
            source.write_text(json.dumps(two))
            runner = SimpleNamespace(directory=root, plan={}, args=SimpleNamespace(
                detector_model=str(source), detector_model_sha256=hashlib.sha256(source.read_bytes()).hexdigest()))
            copied = copy_model(runner, "jbv1-quiet-handoff")
            self.assertEqual(admit_model_copy(root, "jbv1-quiet-handoff", two), two)
            with self.assertRaises(Incomplete):
                admit_model_copy(root, "jbv1-quiet-handoff", two, loader=recipe.load_detector_model)
            self.assertEqual(copied["model"], two)

    def test_raw_and_canonical_retained_copy_changes_each_block_sweep_admission(self):
        for key in ("copied_input_path", "selected_model_path"):
            with self.subTest(key=key), TemporaryDirectory() as directory:
                root = Path(directory)
                copied = fixture_copies(root)
                (root / copied["source"][key]).write_text("{}")
                with self.assertRaises(Incomplete):
                    admit_model_copy(root, "jbv1-sweep-writes", MODEL, loader=recipe.load_detector_model)

    def test_changed_explicit_input_refuses_before_any_android_or_source_setup(self):
        with TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "explicit-six.json"
            source.write_text(json.dumps(MODEL))
            runner = SimpleNamespace(directory=root, plan={}, journal=SimpleNamespace(value={"baseline":{
                "device":{"proxy_ble":True},"obd":{"enabled":False},"slots":{"enabled":False}}}),
                args=SimpleNamespace(detector_model=str(source),detector_model_sha256="0"*64))
            with patch.object(recipe.AndroidDevice,"select") as select, patch.object(recipe,"SixSlotReplaySession") as replay:
                with self.assertRaises(Incomplete):
                    recipe.run_sweep_writes(runner)
                select.assert_not_called()
                replay.assert_not_called()
            self.assertFalse((root / "jbv1-sweep-writes-input.json").exists())


def xml_editor(table=MODEL["sweepDefinitions"]):
    root = ET.Element("hierarchy")

    def node(suffix, text, cls="android.widget.EditText", actions="2097152"):
        return ET.SubElement(
            root,
            "node",
            {
                "package": subject.PACKAGE,
                "resource-id": subject.PACKAGE + ":id/" + suffix,
                "text": text,
                "class": cls,
                "enabled": "true",
                "clickable": "true",
                "visible-to-user": "true",
                "password": "false",
                "bounds": "[10,10][200,60]",
                "actions": actions,
            },
        )

    node("etName", "Unknown")
    node("btSave", "SAVE", "android.widget.Button", "16")
    for i, row in enumerate(table, 1):
        node("etLower" + str(i), editor.ghz(row["lowerMHz"]))
        node("etUpper" + str(i), editor.ghz(row["upperMHz"]))
    return root


def snapshot(root, activity=editor.EDITOR_ACTIVITY):
    return SimpleNamespace(
        raw_xml=ET.tostring(root, encoding="unicode"), foreground_activity=activity
    )


def node(root, suffix):
    return next(
        n for n in root if n.get("resource-id") == subject.PACKAGE + ":id/" + suffix
    )


def cf_action(source, enabled, when=200):
    action = native(source, enabled, when)
    receipt = action["control_receipt"]
    data = json.loads(base64.b64decode(receipt["request_target_base64"]))
    data["selector"] = {
        k: v for k, v in vars(subject._cf_selector()).items() if v is not None
    }
    receipt["request_target_base64"] = base64.b64encode(
        json.dumps(data).encode()
    ).decode()
    return action


def cf_case(enabled=True):
    model = deepcopy(MODEL)
    if not enabled:
        model["userBytes"][1] &= ~8
    target = deepcopy(model)
    target["userBytes"][1] = (
        (target["userBytes"][1] & ~8) if enabled else (target["userBytes"][1] | 8)
    )
    original = queued_reply(model["userBytes"], 120, 1)
    returned = queued_reply(target["userBytes"], 245, 2)
    events = [
        {"state": "session_transport", "active": True},
        command(0x11, (), model, 100, 1),
        original,
        accepted_reply(original, 130),
        command(0x13, target["userBytes"], target, 220, 2),
        command(0x11, (), target, 240, 3),
        returned,
        accepted_reply(returned, 250),
    ]
    before = observation("before", 160)
    source = observation("cf-source", 180, screen="quick_change")
    source["fields"]["quick_cf_visible"] = True
    action = cf_action(source, enabled)
    if enabled:
        events.append(command(0x19, (), target, 260, 4))
        maxr = response(0x20, [5], 262, 3)
        events.extend(
            [maxr, accepted_reply(maxr, 263), command(0x16, (), target, 264, 5)]
        )
        for i, row in enumerate(target["sweepDefinitions"]):
            r = response(0x17, [0x80 | i, *payload(row)[1:]], 265 + i * 2, 4 + i)
            events.extend([r, accepted_reply(r, 266 + i * 2)])
        after = observation("after", 300, screen="current_sweeps")
        after["fields"]["current_sweeps"] = deepcopy(target["sweepDefinitions"])
    else:
        after = observation("after", 300)
    return events, before, action, [before, source, after], model, target


class EditorTests(unittest.TestCase):
    def test_independent_fields_and_disabled_rows_never_come_from_model_expectations(
        self,
    ):
        root = xml_editor()
        fields = editor.read_fields(snapshot(root))
        self.assertEqual(fields["sweep_ranges"], MODEL["sweepDefinitions"])
        self.assertEqual(fields["sweep_editor"]["texts"]["etUpper2"], "34.200")
        node(root, "etUpper2").set("text", "34.300")
        changed = editor.read_fields(snapshot(root))
        self.assertEqual(changed["sweep_ranges"][1]["upperMHz"], 34300)
        self.assertEqual(changed["sweep_ranges"][0], MODEL["sweepDefinitions"][0])
        self.assertEqual(changed["sweep_ranges"][2:], MODEL["sweepDefinitions"][2:])

    def test_partial_duplicate_wrong_domain_or_noneditable_fields_refuse(self):
        for cause in (
            "missing",
            "duplicate",
            "partial",
            "reversed",
            "badzero",
            "wrongclass",
        ):
            root = xml_editor()
            target = node(root, "etUpper2")
            if cause == "missing":
                root.remove(target)
            elif cause == "duplicate":
                root.append(deepcopy(target))
            elif cause == "partial":
                target.set("text", "34.3")
            elif cause == "reversed":
                target.set("text", "33.000")
            elif cause == "badzero":
                node(root, "etUpper6").set("text", "0.000")
            else:
                target.set("class", "android.widget.TextView")
            with self.subTest(cause=cause), self.assertRaises(Incomplete):
                editor.read_editor(snapshot(root))

    def test_current_table_requires_all_six_actual_indices_and_literal_disabled(self):
        root = ET.Element("hierarchy")
        for suffix, text in (
            ("tvMessageTitle", "Current Sweeps"),
            (
                "tvMessage",
                "1:  24050 - 24150\n2:  34100 - 34200\n3:  disabled\n4:  disabled\n5:  disabled\n6:  disabled",
            ),
        ):
            ET.SubElement(
                root,
                "node",
                {
                    "package": subject.PACKAGE,
                    "resource-id": subject.PACKAGE + ":id/" + suffix,
                    "text": text,
                    "visible-to-user": "true",
                    "bounds": "[0,0][100,100]",
                },
            )
        s = snapshot(root, subject.PACKAGE + "/.V1Screen")
        self.assertEqual(editor.read_current(s), MODEL["sweepDefinitions"])
        for wrong in (
            "1:  24050 - 24150\n2:  34100 - 34200",
            node(root, "tvMessage").get("text").replace("6:  disabled", "5:  disabled"),
            node(root, "tvMessage").get("text").replace("disabled", "0 - 0"),
        ):
            with self.subTest(wrong=wrong), self.assertRaises(Incomplete):
                altered = deepcopy(root)
                node(altered, "tvMessage").set("text", wrong)
                editor.read_current(snapshot(altered, subject.PACKAGE + "/.V1Screen"))

    def test_numeric_input_is_exact_field_original_context_and_one_call(self):
        body = editor.read_editor(snapshot(xml_editor()))
        calls = []
        driver = SimpleNamespace(
            _semantic_control=lambda *a, **kw: calls.append((a, kw))
        )
        target = deepcopy(MODEL["sweepDefinitions"])
        target[1]["upperMHz"] = 34300
        editor.EditorNavigation(driver).set_upper(body, target)
        self.assertEqual(len(calls), 1)
        args, kw = calls[0]
        self.assertEqual(args[1].resource_id, subject.PACKAGE + ":id/etUpper2")
        self.assertEqual(args[1].text, "34.200")
        self.assertEqual(kw["parameters"]["text"], "34.300")
        self.assertEqual(
            [n.text for n in kw["parameters"]["context"]],
            ["24.050", "24.150", "34.100"],
        )
        body["capabilities"]["etUpper2"]["actions"] = []
        with self.assertRaises(Incomplete):
            editor.EditorNavigation(driver).set_upper(body, target)
        self.assertEqual(len(calls), 1)


class NavigationTests(unittest.TestCase):
    def test_main_and_connected_menu_keep_exact_activity_scoped_native_labels(self):
        for activity, label in ((".MainActivity", "Sweeps"), (".V1Screen", "SWEEPS")):
            root = ET.Element("hierarchy")
            ET.SubElement(
                root,
                "node",
                {
                    "package": subject.PACKAGE,
                    "resource-id": subject.PACKAGE + ":id/tvSweeps",
                    "text": label,
                    "class": "android.widget.TextView",
                    "visible-to-user": "true",
                    "enabled": "true",
                    "clickable": "true",
                    "actions": "16",
                    "bounds": "[10,10][100,60]",
                },
            )
            raw = ET.tostring(root)
            fields = editor.read_fields(
                SimpleNamespace(
                    raw_xml=raw,
                    foreground_activity=subject.PACKAGE + "/" + activity,
                    nodes=subject.parse_ui(raw),
                )
            )
            self.assertTrue(fields["sweeps_menu_visible"])
            self.assertEqual(fields["sweeps_menu_text"], label)
            for wrong in (
                label.swapcase(),
                "SWEEPS" if label == "Sweeps" else "Sweeps",
            ):
                root[0].set("text", wrong)
                altered = ET.tostring(root)
                derived = editor.read_fields(
                    SimpleNamespace(
                        raw_xml=altered,
                        foreground_activity=subject.PACKAGE + "/" + activity,
                        nodes=subject.parse_ui(altered),
                    )
                )
                self.assertFalse(derived["sweeps_menu_visible"])
                self.assertIsNone(derived["sweeps_menu_text"])

    def navigation(self, fields):
        calls = []

        def semantic(label, selector, **kwargs):
            if not selector.resource_id:
                raise AssertionError(
                    "native semantic click cannot dispatch an id-less toolbar"
                )
            calls.append(("semantic", selector))
            return {"host_bounds_ns": [10, 20]}

        def tap(label, selector, **kwargs):
            self.assertEqual(selector.package, subject.PACKAGE)
            self.assertEqual(selector.class_name, "android.widget.ImageButton")
            self.assertEqual(selector.content_desc, "Navigate up")
            self.assertIs(selector.visible, True)
            self.assertFalse(selector.resource_id)
            calls.append(("tap", selector))
            return {"host_bounds_ns": [10, 20]}

        navigation = subject.Navigation.__new__(subject.Navigation)
        navigation.driver = SimpleNamespace(
            observe=Mock(return_value={"fields": fields}),
            semantic_click=semantic,
            tap=tap,
        )
        navigation.save = Mock()
        navigation.wait = Mock(return_value={"fields": {"screen": "sweeps_catalog"}})
        return navigation, calls

    def test_editor_discard_uses_observed_toolbar_tap_once(self):
        navigation, calls = self.navigation({"screen": "sweeps_editor"})
        navigation.catalog("discard")
        self.assertEqual([kind for kind, _ in calls], ["tap"])

    def test_catalog_return_uses_first_fresh_main_or_dismisses_verified_dialog(self):
        main = observation("main", 80)
        dialog = observation("dialog", 60, screen="current_sweeps")
        dialog["fields"].update(current_sweeps_dismissible=True, current_sweeps_text="1: 24050 - 24150")
        pending = observation("pending", 40, screen="sweeps_catalog")
        stale = observation("before_tap", 1)
        deadline = 20_000_000_000
        for rows, dismiss in (([main], False), ([dialog], True), ([pending, dialog], True),
                              ([stale, pending, main], False)):
            with self.subTest(rows=[row["source_id"] for row in rows]), TemporaryDirectory() as directory:
                navigation, calls = self.navigation({})
                navigation.device = SimpleNamespace(timeout_s=15)
                navigation.runner = Mock()
                driver = navigation.driver
                driver.session_id, driver.boot_id = main["session_id"], main["boot_id"]
                driver.directory, driver.observations = Path(directory), []
                captures = iter(rows)
                driver.observe.side_effect = lambda *a, **kw: driver.observations.append(next(captures))
                with patch.object(subject.time, "monotonic_ns", return_value=100), patch.object(jbv1, "_pump"):
                    witness = navigation.leave_catalog("return", deadline_ns=deadline)
                self.assertEqual(driver.observe.call_count, len(rows))
                self.assertEqual(driver.wait_results[0]["observation_deadline_ns"], deadline)
                if dismiss:
                    self.assertEqual([kind for kind, _ in calls], ["tap", "semantic"])
                    self.assertEqual(calls[-1][1].text, "OK")
                    self.assertEqual(navigation.wait.call_args.kwargs["deadline_ns"], deadline)
                else:
                    self.assertEqual([kind for kind, _ in calls], ["tap"])
                    self.assertEqual(witness, main)
                    navigation.wait.assert_not_called()

    def test_menu_click_uses_fresh_activity_scoped_observed_caption(self):
        for screen, label in (("main", "Sweeps"), ("v1", "SWEEPS")):
            navigation, calls = self.navigation({"screen": screen})
            navigation.wait.side_effect = [
                {"fields": {"sweeps_menu_visible": True, "sweeps_menu_text": label}},
                {"fields": {"screen": "sweeps_catalog"}},
            ]
            navigation.catalog("catalog")
            self.assertEqual(len(calls), 2)
            self.assertEqual(calls[-1][1].resource_id, subject.PACKAGE + ":id/tvSweeps")
            self.assertEqual(calls[-1][1].text, label)


class InventoryTests(unittest.TestCase):
    def fixture(self):
        rows = [{"name": "A"}, {"name": "B.G2"}]
        entries = []
        for index, row in enumerate(rows):
            root = xml_editor()
            node(root, "etName").set("text", row["name"].removesuffix(".G2"))
            node(root, "etUpper2").set("text", str(34 + index) + ".400")
            if index == 0:
                # Gen1-only named sets are actual readable bodies, not the
                # selected owned K/Ka fixture, and may omit K entirely.
                node(root, "etLower1").set("text", "0")
                node(root, "etUpper1").set("text", "0")
            fields = editor.read_fields(snapshot(root))
            entries.append({"catalog_name": row["name"], "witness": {"fields": fields}})
        target = deepcopy(MODEL["sweepDefinitions"])
        target[1]["upperMHz"] = 34300
        return rows, entries, target

    def test_pairwise_named_and_owned_target_gate_preserves_logical_bodies(self):
        rows, entries, target = self.fixture()
        proof = editor.admit_inventory(
            rows, entries, MODEL["sweepDefinitions"], target, after_catalog=rows
        )
        self.assertEqual(editor.verify_inventory(proof, proof)["result"], "PASS")
        self.assertFalse(proof["pushed_sweep_value_restored"])
        for wanted in (MODEL["sweepDefinitions"], target):
            altered = deepcopy(entries)
            altered[1]["witness"]["fields"]["sweep_editor"]["ranges"] = deepcopy(wanted)
            with self.assertRaises(Incomplete):
                editor.admit_inventory(
                    rows, altered, MODEL["sweepDefinitions"], target, after_catalog=rows
                )

    def test_partial_duplicate_named_or_final_body_change_refuses(self):
        rows, entries, target = self.fixture()
        for cause in ("partial", "duplicate", "metadata"):
            changed = deepcopy(entries)
            after = deepcopy(rows)
            if cause == "partial":
                changed.pop()
            elif cause == "duplicate":
                changed[1]["witness"]["fields"]["sweep_editor"]["ranges"] = deepcopy(
                    changed[0]["witness"]["fields"]["sweep_editor"]["ranges"]
                )
            else:
                after[0]["pushed"] = "changed"
            with self.subTest(cause=cause), self.assertRaises(Incomplete):
                editor.admit_inventory(
                    rows,
                    changed,
                    MODEL["sweepDefinitions"],
                    target,
                    after_catalog=after,
                )
        proof = editor.admit_inventory(
            rows, entries, MODEL["sweepDefinitions"], target, after_catalog=rows
        )
        changed = deepcopy(proof)
        changed["bodies"]["A"]["ranges"][1]["upperMHz"] += 1
        with self.assertRaises(Incomplete):
            editor.verify_inventory(proof, changed)


class CfTests(unittest.TestCase):
    def grade(self, case):
        events, before, action, after, model, target = case
        return subject.grade_cf_transition(
            events,
            before,
            action,
            after,
            original_model=model,
            enabled=not bool(target["userBytes"][1] & 8),
            baseline_event_index=1,
            deadline_ns=400,
            event_end_index=len(events),
            closed_ns=400,
        )

    def test_cf_on_requires_full_six_read_and_cf_off_fresh_original_user_bytes(self):
        self.assertEqual(self.grade(cf_case(True))["result"], "PASS")
        self.assertEqual(self.grade(cf_case(False))["result"], "PASS")

    def test_cf_wrong_write_nonowned_model_missing_zero_slot_and_unclocked_tail_refuse(
        self,
    ):
        for cause in ("wrong13", "volume", "unused", "retirement", "helper", "query"):
            case = cf_case()
            if cause == "wrong13":
                case[0][4]["accepted"] = False
            elif cause == "volume":
                case[0][4]["modelState"]["savedMainVolume"] = 5
            elif cause == "unused":
                case[0][:] = [
                    e
                    for e in case[0]
                    if not (
                        e.get("state")
                        in ("notification_requested", "notification_accepted")
                        and subject._packet(e) is not None
                        and subject._packet(e)[3] == 0x17
                        and subject._packet(e)[5] == 0x85
                    )
                ]
            elif cause == "retirement":
                case[0].append({"state": "session_transport", "active": False})
            elif cause == "helper":
                case[3][-1]["observer_apk_sha256"] = "c" * 64
            else:
                case[0][5]["accepted"] = False
            with self.subTest(cause=cause):
                self.assertNotEqual(self.grade(case)["result"], "PASS")


class ReadinessTests(unittest.TestCase):
    def session(self, directory):
        case = make_case()
        events = deepcopy(
            case[0][
                : next(i for i, e in enumerate(case[0]) if e.get("commandID") == 0x15)
            ]
        )
        # Existing initial q19 and q16 are followed by the exact other settings.
        for i, (request, pid, data) in enumerate(
            (
                (1, 2, list(b"v4.1038")),
                (
                    0x3C,
                    0x3D,
                    [
                        MODEL[k]
                        for k in (
                            "mainVolume",
                            "mutedVolume",
                            "savedMainVolume",
                            "savedMutedVolume",
                        )
                    ],
                ),
                (0x22, 0x23, list(bytes.fromhex("1261A85DC0228CA080E8"))),
                (0x11, 0x12, MODEL["userBytes"]),
            )
        ):
            events.append(command(request, (), MODEL, 151 + i * 3, 3 + i))
            r = response(pid, data, 152 + i * 3, 8 + i)
            events.extend([r, accepted_reply(r, 153 + i * 3)])
        events.append({**idle_event(170), "globalTxSequence": 12})
        s = subject.SixSlotReplaySession.__new__(subject.SixSlotReplaySession)
        s.original_model = deepcopy(MODEL)
        s.events = events
        s.scenario = "jbv1-programming"
        s._released = False
        s._six_release_attempted = False
        s.clock = lambda: 1.0
        s.health_problem = lambda: ""
        s.log_path = Path(directory) / "log"
        s.log_path.write_text("paused\nreqStartAlertData — alert table enabled\n")
        return s

    def test_readiness_admits_six_without_ever_using_two_slot_audio_checker(self):
        with TemporaryDirectory() as d:
            session = self.session(d)
            with patch(
                "behavior_capture.accepted_capture_replies",
                side_effect=AssertionError(
                    "historical audio checker cannot grade six slots"
                ),
            ):
                self.assertTrue(session.paused_ready())
            self.assertEqual(
                len(session.six_settings()["sweeps"]["definition_readbacks"]), 6
            )

    def test_missing_unused_slot_wrong_original_or_authored_start_cannot_release(self):
        with TemporaryDirectory() as d:
            s = self.session(d)
            s.original_model["sweepDefinitions"][1]["upperMHz"] = 34300
            self.assertFalse(s.paused_ready())
            s = self.session(d)
            s.events.append({"state": "stimulus_requested"})
            with self.assertRaises(subject.CaptureError):
                s.paused_ready()

    def test_release_has_own_six_slot_proof_durable_intent_and_one_terminal_write(self):
        with TemporaryDirectory() as d:
            s = self.session(d)
            clock = SimpleNamespace(now=1.0)
            s.clock = lambda: clock.now
            s.sleep = lambda seconds: setattr(clock, "now", clock.now + seconds)
            s.out_dir = Path(d)
            s.master_fd = 42
            calls = []

            def write(fd, data):
                self.assertTrue((Path(d) / "six-slot-release-intent.json").is_file())
                calls.append((fd, data))
                return 1

            with patch.object(subject.os, "write", side_effect=write):
                result = s.release_after_idle(3, timeout_s=1)
                with self.assertRaises(ValueError):
                    s.release_after_idle(3, timeout_s=1)
            self.assertEqual(calls, [(42, b" ")])
            self.assertTrue(s._released)
            self.assertEqual(result["transport_outcome"], "command_written")
            self.assertEqual(
                len(result["settings"]["sweeps"]["definition_readbacks"]), 6
            )

    def test_lost_release_write_is_not_retried_or_promoted_to_released(self):
        with TemporaryDirectory() as d:
            s = self.session(d)
            clock = SimpleNamespace(now=1.0)
            s.clock = lambda: clock.now
            s.sleep = lambda seconds: setattr(clock, "now", clock.now + seconds)
            s.out_dir = Path(d)
            s.master_fd = 42
            with patch.object(
                subject.os, "write", side_effect=OSError("lost owned PTY reply")
            ) as write:
                with self.assertRaises(OSError):
                    s.release_after_idle(3, timeout_s=1)
                with self.assertRaises(ValueError):
                    s.release_after_idle(3, timeout_s=1)
            self.assertEqual(write.call_count, 1)
            self.assertFalse(s._released)
            receipt = json.loads(
                (Path(d) / "six-slot-release-receipt.json").read_text()
            )
            self.assertEqual(receipt["transport_outcome"], "uncertain")


def save_case(model, *, offset=500, sequence=3, tx=2, prefix="write"):
    case = make_case(model, offset=offset, sequence=sequence, tx=tx, prefix=prefix)
    source = next(r for r in case[3] if r["source_id"] == case[2]["source_id"])
    source["foreground_activity"] = editor.EDITOR_ACTIVITY
    source["fields"] = editor.read_fields(
        snapshot(xml_editor(case[4]["sweepDefinitions"]))
    )
    case[2]["raw_source"]["foreground_activity"] = source["foreground_activity"]
    receipt = case[2]["control_receipt"]
    data = json.loads(base64.b64decode(receipt["request_target_base64"]))
    data["selector"] = editor.SAVE_TARGET
    data["path"][0]["text"] = "SAVE"
    for kind in ("target_", "anchor_"):
        receipt[kind + "text"] = "SAVE"
    receipt["request_target_base64"] = base64.b64encode(
        json.dumps(data).encode()
    ).decode()
    case[2]["target"]["text"] = "SAVE"
    return case


def owned_case():
    cf = cf_case(True)
    on = cf[-1]
    # Keep only through the actual post-CF11/12, before its sweep reads.
    first = deepcopy(cf[0][:8])
    written = save_case(on)
    events = first + written[0][1:]
    before_cf, source_cf = cf[3][:2]
    observations = [before_cf, source_cf, *written[3]]
    driver = SimpleNamespace(
        observations=observations,
        actions=[cf[2], written[2]],
        session_id=before_cf["session_id"],
        boot_id=before_cf["boot_id"],
    )
    owner = subject.Owner.__new__(subject.Owner)
    owner.original = deepcopy(MODEL)
    owner.driver = driver
    owner.runner = SimpleNamespace(replay=SimpleNamespace(events=events))
    owner.pending_uncommitted = False
    owner.data = {
        "anchor_index": 1,
        "generation": 1,
        "intents": [
            {
                "id": 1,
                "kind": "cf",
                "enabled": True,
                "before_model": MODEL,
                "target_user_bytes": on["userBytes"],
                "event_start_index": 2,
                "deadline_ns": 500,
                "action": cf[2],
            },
            {
                "id": 2,
                "kind": "write",
                "before_model": on,
                "before_main": written[1],
                "target_sweeps": written[4]["sweepDefinitions"],
                "event_start_index": len(first),
                "deadline_ns": 1000,
                "action": written[2],
                "restoring": False,
                "result": {"result": "INCOMPLETE"},
            },
        ],
    }
    return owner, events, written, on


class OwnershipTests(unittest.TestCase):
    def test_explicit_sdk_index_flag_owns_actual_literal_batch_but_not_a_mixed_sender(
        self,
    ):
        owner, events, written, on = owned_case()
        owner.data["index_flag"] = 0x80
        for index, row in enumerate(events):
            if row.get("commandID") == 0x15:
                data = bytearray.fromhex(row["payloadHex"])
                data[0] |= 0x80
                events[index] = command(
                    0x15,
                    data,
                    row["modelState"],
                    row["hostMonotonicNs"],
                    row["commandSequence"],
                )
        self.assertEqual(owner.current(events), written[4])
        slot = next(i for i, r in enumerate(events) if r.get("commandID") == 0x15)
        row = events[slot]
        data = bytearray.fromhex(row["payloadHex"])
        data[0] &= ~0x80
        events[slot] = command(
            0x15,
            data,
            row["modelState"],
            row["hostMonotonicNs"],
            row["commandSequence"],
        )
        with self.assertRaises(Incomplete):
            owner.current(events)

    def test_actual_cf_and_full_batch_only_change_owned_model_fields(self):
        owner, events, written, on = owned_case()
        actual = owner.current(events)
        self.assertEqual(actual, written[4])
        self.assertFalse(owner.pending_uncommitted)
        self.assertEqual(owner.batch_positions[2], 6)
        for key in MODEL:
            if key not in {"userBytes", "sweepDefinitions"}:
                self.assertEqual(actual[key], MODEL[key])

    def test_wrong_native_source_duplicate_or_nonowned_state_refuses(self):
        for cause in (
            "raw_source",
            "helper",
            "volume",
            "generation",
            "retired",
            "duplicate",
        ):
            owner, events, written, on = owned_case()
            if cause == "raw_source":
                written[2]["raw_source"]["sha256"] = "c" * 64
            elif cause == "helper":
                written[2]["control_receipt"]["observer_apk_sha256"] = "c" * 64
            elif cause == "volume":
                next(e for e in events if e.get("commandID") == 0x15)["modelState"][
                    "savedMutedVolume"
                ] = 3
            elif cause == "generation":
                next(e for e in events if e.get("commandID") == 0x15)[
                    "transportGeneration"
                ] = 3
            elif cause == "retired":
                events.append({"state": "session_transport", "active": False})
            else:
                last = next(
                    e for e in reversed(events) if e.get("state") == "detector_command"
                )
                events.append(
                    command(
                        0x15,
                        payload(written[4]["sweepDefinitions"][0]),
                        written[4],
                        900,
                        last["commandSequence"] + 1,
                    )
                )
            with self.subTest(cause=cause), self.assertRaises(Incomplete):
                owner.current(events)

    def test_partial_batch_remains_owned_pending_until_original_full_batch_commits(
        self,
    ):
        owner, events, written, on = owned_case()
        # A lost final packet leaves the old active table and all staging owned.
        last_write = next(
            i
            for i, e in enumerate(events)
            if e.get("commandID") == 0x15 and bytes.fromhex(e["payloadHex"])[0] & 0x40
        )
        events = events[:last_write]
        self.assertEqual(owner.current(events), on)
        self.assertTrue(owner.pending_uncommitted)
        # A separately journaled original-body Save overwrites every pending
        # index. This is preservation, not promotion of the failed write.
        original_table = deepcopy(on["sweepDefinitions"])
        source = deepcopy(
            next(
                r
                for r in owner.driver.observations
                if r["source_id"] == written[2]["source_id"]
            )
        )
        source["source_id"] = "original-save-source"
        source["host_bounds_ns"] = [880, 890]
        source["fields"] = editor.read_fields(snapshot(xml_editor(original_table)))
        action = deepcopy(written[2])
        action.update(source_id=source["source_id"], host_bounds_ns=[900, 910])
        action["raw_source"].update(host_bounds_ns=source["host_bounds_ns"])
        owner.driver.observations.append(source)
        owner.data["intents"].append(
            {
                "id": 3,
                "kind": "write",
                "restoring": True,
                "before_model": on,
                "before_main": written[1],
                "target_sweeps": original_table,
                "event_start_index": len(events),
                "deadline_ns": 1200,
                "action": action,
            }
        )
        seq = next(
            e["commandSequence"]
            for e in reversed(events)
            if e.get("state") == "detector_command"
        )
        for i, value in enumerate(original_table):
            events.append(
                command(0x15, payload(value, i == 5), on, 920 + i, seq + i + 1)
            )
        self.assertEqual(owner.current(events), on)
        self.assertFalse(owner.pending_uncommitted)
        self.assertEqual(owner.batch_positions[3], 6)
        self.assertEqual(owner.data["intents"][1]["result"]["result"], "INCOMPLETE")

    def test_lost_save_reply_can_own_exact_effect_only_for_recovery(self):
        owner, events, written, on = owned_case()
        action = written[2]
        action.update(outcome="error", error_code="uncertain_dispatch")
        action["control_receipt"]["response_admitted"] = False
        for k in ("accepted", "action_attempted"):
            action["control_receipt"].pop(k)
        self.assertEqual(owner.current(events), written[4])
        action["raw_source"]["sha256"] = "c" * 64
        with self.assertRaises(Incomplete):
            owner.current(events)

    def test_stored_body_changed_with_wire_original_uses_cleanup_only_original_batch(
        self,
    ):
        owner, events, written, on = owned_case()
        fields = {
            "screen": "v1",
            "connected": True,
            "device_generation": "GN2",
            "app_info": "fixture app",
            "programming_profile_label": "Unknown",
            "mode": "L",
        }
        owner.data["baseline"] = {"witness": {"fields": deepcopy(fields)}}
        owner.data["original_catalog"] = [{"name": "A"}, {"name": "B"}]
        owner.pending_uncommitted = False
        owner.navigation = SimpleNamespace(
            catalog=Mock(
                return_value={
                    "fields": {
                        "screen": "sweeps_catalog",
                        "catalog": [
                            *owner.data["original_catalog"],
                            {"name": "Unknown.G2"},
                        ],
                    }
                }
            ),
            editor=Mock(
                return_value=(
                    {
                        "fields": {
                            "sweep_editor": {
                                "name": "Unknown",
                                "ranges": written[4]["sweepDefinitions"],
                            }
                        }
                    },
                    {},
                )
            ),
            reconnect=Mock(
                return_value={"witness": {"fields": fields}, "model": MODEL}
            ),
        )
        owner.save = Mock()
        owner.current = Mock(side_effect=[on, on, MODEL])
        owner._save_bound = Mock(return_value=True)
        owner.write = Mock()
        owner.cf = Mock()
        owner.restore_live()
        owner.write.assert_called_once_with(
            MODEL["sweepDefinitions"], restoring=True, cleanup_only=True
        )
        owner.cf.assert_called_once_with(False)
        self.assertEqual(owner.data["intents"][1]["result"]["result"], "INCOMPLETE")
        self.assertEqual(owner.data["protocol_restoration"], "verified")

    def test_restoration_refuses_repeat_original_batch_and_unowned_stored_body(self):
        for cause in ("repeat", "unowned"):
            owner, events, written, on = owned_case()
            if cause == "repeat":
                owner.data["intents"][1]["restoring"] = True
            else:
                bad = deepcopy(written[4]["sweepDefinitions"])
                bad[0]["upperMHz"] += 1
                owner.navigation = SimpleNamespace(
                    catalog=Mock(return_value={}),
                    editor=Mock(
                        return_value=(
                            {
                                "fields": {
                                    "sweep_editor": {"name": "Unknown", "ranges": bad}
                                }
                            },
                            {},
                        )
                    ),
                )
                owner.current = Mock(return_value=on)
                with self.assertRaises(Incomplete):
                    owner.restore_live()
                continue
            # Original-write repeat guard is checked before any reconnect/input.
            owner.current = Mock(return_value=written[4])
            with self.assertRaises(Incomplete):
                owner.write(MODEL["sweepDefinitions"], restoring=True)


class OfflineCleanupTests(unittest.TestCase):
    def owner(self):
        owner = subject.Owner.__new__(subject.Owner)
        owner.original = deepcopy(MODEL)
        owner.runner = SimpleNamespace(replay=None)
        owner.data = {
            "protocol_restoration": "verified",
            "source_finished": {"original_full_model_verified": True},
            "cache_cleanup": "required",
            "sweep_inventory": {},
        }
        owner.navigation = SimpleNamespace(
            cold_main=Mock(
                return_value={"fields": {"screen": "main", "connected": False}}
            ),
            inventory=Mock(return_value={}),
        )
        owner.save = Mock()
        return owner

    def test_no_cold_process_input_before_model_source_or_unresolved_delete_admission(
        self,
    ):
        for cause in ("model", "source", "live", "navigation", "confirmation"):
            owner = self.owner()
            if cause == "model":
                owner.data["protocol_restoration"] = "unverified"
            elif cause == "source":
                owner.data.pop("source_finished")
            elif cause == "live":
                owner.runner.replay = object()
            elif cause == "navigation":
                owner.data["delete_navigation"] = {"status": "attempted"}
            else:
                owner.data["delete_confirmation"] = {"status": "attempted"}
            with self.subTest(cause=cause), self.assertRaises(Incomplete):
                owner.cleanup_cache()
            owner.navigation.cold_main.assert_not_called()

    def test_once_durable_cold_main_precedes_first_offline_catalog_and_uncertain_stop_is_not_retried(
        self,
    ):
        owner = self.owner()
        order = []

        def cold(label):
            self.assertEqual(
                owner.data["cache_offline_restart"]["status"], "intent_recorded"
            )
            self.assertTrue(owner.save.called)
            order.append("cold_main")
            return {"fields": {"screen": "main", "connected": False}}

        owner.navigation.cold_main.side_effect = cold

        def inherited(instance):
            order.append("offline_catalog")
            self.assertEqual(
                instance.data["cache_offline_restart"]["status"], "verified"
            )
            return {"check": "jbv1_sweep_cache_cleanup", "result": "PASS"}

        with (
            patch.object(subject.CacheOwner, "cleanup_cache", inherited),
            patch.object(subject, "verify_inventory", return_value={"result": "PASS"}),
        ):
            owner.cleanup_cache()
        self.assertEqual(order, ["cold_main", "offline_catalog"])
        owner.navigation.cold_main.assert_called_once_with("sweep_write_cache_offline")
        owner = self.owner()
        owner.navigation.cold_main.side_effect = Incomplete("uncertain process stop")
        for _ in range(2):
            with self.assertRaises(Incomplete):
                owner.cleanup_cache()
        owner.navigation.cold_main.assert_called_once()
        self.assertEqual(owner.data["cache_offline_restart"]["status"], "unverified")


class FinalSealTests(unittest.TestCase):
    """Exercise immutable sealing; the separate pure contracts grade packets."""

    def fixture(self, directory):
        root = Path(directory)
        source = root / "jbv1/replay/behavior_replay_result.json"
        source.parent.mkdir(parents=True)
        events = [
            command(0x11, b"", MODEL, 100, 1),
            command(0x01, b"", MODEL, 170, 2),
            {"state": "notification_accepted", "hostMonotonicNs": 190},
            command(0x01, b"", MODEL, 350, 3),
            {"state": "stopping", "sessionTransportActive": True},
            {"state": "stopped"},
        ]
        ui = root / "ui.xml"
        ui.write_bytes(ET.tostring(xml_editor()))
        projection = editor.read_fields(snapshot(xml_editor()))
        witness = {
            "ui_xml_path": ui.name,
            "ui_xml_sha256": hashlib.sha256(ui.read_bytes()).hexdigest(),
            "foreground_activity": editor.EDITOR_ACTIVITY,
            "fields": projection,
        }
        owner = subject.Owner.__new__(subject.Owner)
        owner.original = deepcopy(MODEL)
        owner.runner = SimpleNamespace(directory=root, replay=None)
        owner.driver = SimpleNamespace(directory=root, observations=[witness])
        admitted = fixture_copies(root)
        fixture_copy = root / admitted["source"]["selected_model_path"]
        owner.proof = {
            "fixture_source": admitted["source"]
        }
        owner.save = Mock()
        owner.pending_uncommitted = False
        owner.data = {
            "anchor_index": 0,
            "generation": 1,
            "protocol_restoration": "verified",
            "intents": [],
        }
        for index, (kind, enabled, restoring) in enumerate(
            (
                ("cf", True, False),
                ("write", None, False),
                ("write", None, True),
                ("cf", False, False),
            ),
            1,
        ):
            owner.data["intents"].append(
                {
                    "id": index,
                    "kind": kind,
                    "enabled": enabled,
                    "restoring": restoring,
                    "before_model": deepcopy(MODEL),
                    "before_main": {},
                    "baseline": {"baseline_event_index": 0},
                    "target_sweeps": deepcopy(MODEL["sweepDefinitions"]),
                    "event_start_index": 1,
                    "action": {},
                    "status": "verified",
                    "result": {"result": "PASS"},
                    "event_end_index": 2,
                    "closed_ns": 200,
                    "deadline_ns": 300,
                }
            )
        final = {"events": events, "graceful_stop_confirmed": True, "returncode": 0}
        self.write_source(owner, source, final)
        return owner, source, final

    def write_source(self, owner, source, final):
        source.write_text(json.dumps(final))
        digest = hashlib.sha256(source.read_bytes()).hexdigest()
        owner.proof["replay_sha256"] = digest
        return digest

    def seal(self, owner):
        return owner.seal_final(owner.proof["replay_sha256"])

    def test_final_drain_joins_late_preclose_row_without_moving_deadline_or_clocks(
        self,
    ):
        with TemporaryDirectory() as directory:
            owner, path, final = self.fixture(directory)
            with (
                patch.object(
                    subject, "grade_cf_transition", return_value={"result": "PASS"}
                ) as cf,
                patch.object(
                    subject, "grade_sweep_write", return_value={"result": "PASS"}
                ) as write,
            ):
                self.assertEqual(len(self.seal(owner)), 4)
            for call in [*cf.call_args_list, *write.call_args_list]:
                self.assertEqual(call.args[0], final["events"][:4])
                self.assertEqual(call.kwargs["event_end_index"], 3)
                self.assertEqual(call.kwargs["deadline_ns"], 300)
                self.assertEqual(
                    call.kwargs.get("closed_ns", call.kwargs.get("observed_until_ns")),
                    200,
                )
            self.assertEqual(owner.data["qualification"], "verified")
            for intent in owner.data["intents"]:
                self.assertEqual(intent["provisional_boundary"]["event_end_index"], 2)
                self.assertEqual(intent["closed_ns"], 200)

    def test_final_source_identity_retirement_terminal_and_late_model_conflicts_refuse(
        self,
    ):
        causes = (
            "hash",
            "conflicting_hash",
            "live",
            "bad_json",
            "retired",
            "model",
            "unowned_write",
            "stopping_false",
            "duplicate_stop",
            "missing_stop",
            "duplicate_stopped",
            "post_callback",
            "post_delayed",
            "returncode",
        )
        for cause in causes:
            with self.subTest(cause=cause), TemporaryDirectory() as directory:
                owner, source, final = self.fixture(directory)
                events = final["events"]
                if cause == "hash":
                    source.write_text(source.read_text() + " ")
                elif cause == "bad_json":
                    source.write_text("{")
                    owner.proof["replay_sha256"] = hashlib.sha256(
                        source.read_bytes()
                    ).hexdigest()
                elif cause == "live":
                    owner.runner.replay = object()
                else:
                    if cause == "conflicting_hash":
                        owner.data["source_finished"] = {"replay_sha256": "c" * 64}
                    elif cause == "retired":
                        events.insert(
                            3, {"state": "session_transport", "active": False}
                        )
                    elif cause == "model":
                        events[3]["modelState"]["savedMutedVolume"] += 1
                    elif cause == "unowned_write":
                        events[3] = command(
                            0x13, bytes(MODEL["userBytes"]), MODEL, 350, 3
                        )
                    elif cause == "stopping_false":
                        events[-2]["sessionTransportActive"] = False
                    elif cause == "duplicate_stop":
                        events.insert(-1, deepcopy(events[-2]))
                    elif cause == "missing_stop":
                        events.pop(-2)
                    elif cause == "duplicate_stopped":
                        events.append(deepcopy(events[-1]))
                    elif cause in {"post_callback", "post_delayed"}:
                        events.insert(
                            -1,
                            {
                                "state": "detector_command"
                                if cause == "post_callback"
                                else "notification_delayed"
                            },
                        )
                    elif cause == "returncode":
                        final["returncode"] = 1
                    self.write_source(owner, source, final)
                with self.assertRaises((Incomplete, ValueError)):
                    self.seal(owner)
                self.assertEqual(owner.data["protocol_restoration"], "unverified")
                self.assertEqual(owner.data["qualification"], "unverified")

    def test_changed_raw_projection_and_original_failed_result_cannot_be_promoted(self):
        for cause in (
            "raw_hash",
            "projection",
            "live_failure",
            "extra_intent",
            "fixture_copy",
        ):
            with self.subTest(cause=cause), TemporaryDirectory() as directory:
                owner, source, final = self.fixture(directory)
                if cause == "raw_hash":
                    (Path(directory) / "ui.xml").write_text("<hierarchy/>")
                elif cause == "fixture_copy":
                    (Path(directory) / "jbv1-sweep-writes-model.json").write_text("{}")
                elif cause == "projection":
                    owner.driver.observations[0]["fields"]["sweep_name"] = "another"
                elif cause == "live_failure":
                    owner.data["intents"][1]["result"] = {"result": "INCOMPLETE"}
                else:
                    owner.data["intents"].append(deepcopy(owner.data["intents"][-1]))
                with (
                    patch.object(
                        subject, "grade_cf_transition", return_value={"result": "PASS"}
                    ),
                    patch.object(
                        subject, "grade_sweep_write", return_value={"result": "PASS"}
                    ),
                ):
                    if cause in {"raw_hash", "projection", "fixture_copy"}:
                        with self.assertRaises(Incomplete):
                            self.seal(owner)
                    else:
                        self.seal(owner)
                        self.assertEqual(owner.data["qualification"], "unverified")
                        if cause == "live_failure":
                            self.assertEqual(
                                owner.data["intents"][1]["sealed_result"]["result"],
                                "INCOMPLETE",
                            )


class RecipeTests(unittest.TestCase):
    def test_shared_android_recovery_blocks_unverified_sweep_owner_but_attempts_timeout_independently(
        self,
    ):
        for app_owner_present in (False, True):
            with (
                self.subTest(app_owner_present=app_owner_present),
                TemporaryDirectory() as directory,
            ):
                root = Path(directory)
                identity = {"git": "fixture", "image": "fixture-image"}
                (root / subject.RECOVERY_FILE).write_text(
                    json.dumps(
                        {
                            "schema": 1,
                            "scope": subject.SCOPE,
                            "binding": {"identity": identity},
                            "restoration": "required",
                            "intents": [],
                        }
                    )
                )
                if app_owner_present:
                    (root / jbv1.RECOVERY_FILE).write_text(
                        json.dumps(
                            {
                                "schema": 1,
                                "identity": identity,
                                "package": subject.PACKAGE,
                                "baseline": {
                                    "connected": False,
                                    "foreground_activity": subject.PACKAGE
                                    + "/.MainActivity",
                                },
                                "settings_intents": [],
                            }
                        )
                    )
                (root / jbv1.AWAKE_FILE).write_text("{}")
                runner = SimpleNamespace(directory=root, expected=identity, replay=None)
                with (
                    patch.object(
                        jbv1, "_restore_awake", return_value="verified"
                    ) as timeout,
                    patch("android.AndroidDevice.select") as select,
                    self.assertRaises(Incomplete),
                ):
                    jbv1.restore_android(runner)
                timeout.assert_called_once()
                select.assert_not_called()

    def test_shared_app_restore_guard_requires_full_original_and_owned_catalog_even_without_intents(
        self,
    ):
        for cause in (
            None,
            "empty_intents",
            "protocol",
            "cache",
            "identity",
            "source",
            "disk",
            "live",
        ):
            with self.subTest(cause=cause), TemporaryDirectory() as directory:
                root = Path(directory)
                replay = root / "jbv1/replay"
                replay.mkdir(parents=True)
                raw = b'{"fixture":true}'
                (replay / "behavior_replay_result.json").write_bytes(raw)
                (replay / "detector-state.json").write_text(json.dumps(MODEL))
                admitted = fixture_copies(root)
                fixture_copy = root / admitted["source"]["selected_model_path"]
                data = {
                    "schema": 1,
                    "scope": subject.SCOPE,
                    "binding": {
                        "identity": {"git": "fixture", "image": "fixture-image"}
                    },
                    "original_model": MODEL,
                    "intents": [],
                    "protocol_restoration": "verified",
                    "cache_cleanup": "verified",
                    "restoration": "verified",
                    "source_finished": {
                        "original_full_model_verified": True,
                        "replay_sha256": hashlib.sha256(raw).hexdigest(),
                        "fixture_sha256": hashlib.sha256(
                            fixture_copy.read_bytes()
                        ).hexdigest(),
                    },
                }
                runner = SimpleNamespace(
                    directory=root,
                    replay=None,
                    expected={"git": "fixture", "image": "fixture-image"},
                )
                if cause == "empty_intents":
                    data["restoration"] = "required"
                elif cause == "protocol":
                    data["protocol_restoration"] = "unverified"
                elif cause == "cache":
                    data["cache_cleanup"] = "unverified"
                elif cause == "identity":
                    data["binding"]["identity"]["image"] = "different"
                elif cause == "source":
                    (replay / "behavior_replay_result.json").write_bytes(raw + b" ")
                elif cause == "disk":
                    changed = deepcopy(MODEL)
                    changed["savedMutedVolume"] += 1
                    (replay / "detector-state.json").write_text(json.dumps(changed))
                elif cause == "copy":
                    fixture_copy.write_text("{}")
                elif cause == "live":
                    runner.replay = object()
                (root / subject.RECOVERY_FILE).write_text(json.dumps(data))
                if cause is None:
                    self.assertEqual(recipe.assert_restored(runner), "verified")
                else:
                    with self.assertRaises(Incomplete):
                        recipe.assert_restored(runner)

    def fixture_file(self, root):
        path = root / "explicit-six-slot.json"
        path.write_text(
            json.dumps(
                {
                    "schema": 1,
                    "original_model": MODEL,
                }
            )
        )
        return {
            "path": str(path),
            "sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
        }

    def test_seed_is_new_explicit_six_slot_and_all_four_volumes_remain_distinct(self):
        with TemporaryDirectory() as directory:
            root = Path(directory)
            fixture = self.fixture_file(root)
            self.assertEqual(
                recipe.load_detector_model(
                    fixture["path"], expected_sha256=fixture["sha256"]
                )["model"],
                MODEL,
            )
            for cause in (
                "ambiguous_root",
                "two_slots",
                "wrong_edge",
                "cf_on",
                "digest",
            ):
                body = json.loads(Path(fixture["path"]).read_text())
                if cause == "ambiguous_root":
                    body["schemaVersion"] = 1
                elif cause == "two_slots":
                    body["original_model"]["sweepDefinitions"] = body["original_model"][
                        "sweepDefinitions"
                    ][:2]
                elif cause == "wrong_edge":
                    body["original_model"]["sweepDefinitions"][1]["upperMHz"] += 1
                elif cause == "cf_on":
                    body["original_model"]["userBytes"][1] &= ~8
                path = root / (cause + ".json")
                path.write_text(json.dumps(body))
                item = {
                    "path": str(path),
                    "sha256": "c" * 64
                    if cause == "digest"
                    else hashlib.sha256(path.read_bytes()).hexdigest(),
                }
                with (
                    self.subTest(cause=cause),
                    self.assertRaises((Incomplete, ValueError)),
                ):
                    recipe.load_detector_model(
                        item["path"], expected_sha256=item["sha256"]
                    )

    def execute(
        self, directory, *, failure=None, restore_failure=None, version="2026.11.04"
    ):
        root = Path(directory)
        calls = []
        fixture = self.fixture_file(root)
        device = Mock()
        device.adb = "fixture-adb"
        device.info.return_value = SimpleNamespace(
            serial="fixture-serial", boot_id="fixture-boot"
        )
        device.package_info.return_value = SimpleNamespace(
            version_name=version, version_code="2026110400"
        )
        device.launch.side_effect = lambda package: calls.append("launch")
        device.snapshot.side_effect = lambda: (
            calls.append("snapshot")
            or SimpleNamespace(foreground_activity=subject.PACKAGE + "/.MainActivity")
        )
        driver = Mock()
        nav = Mock()
        nav.inventory.return_value = {"catalog_capture": {"fields": {"catalog": []}}}
        nav.connect.return_value = 0
        nav.baseline.return_value = {
            "model": MODEL,
            "wire": {"transport_generation": 1},
            "witness": {"observer_apk_sha256": "b" * 64},
        }
        owner = Mock()
        owner.data = {"protocol_restoration": "required"}
        if failure is not None:
            owner.write.side_effect = failure

        def restore():
            calls.append("restore")
            if restore_failure is not None:
                raise restore_failure
            owner.data["protocol_restoration"] = "verified"

        owner.restore_live.side_effect = restore
        owner.cleanup_cache.return_value = {
            "check": recipe.CACHE_CHECK,
            "result": "PASS",
        }
        owner.seal_final.return_value = [{"result": "PASS"} for _ in range(4)]
        sessions = []

        class Replay:
            def __init__(self, executable, out_dir, scenario, **kwargs):
                self.out_dir = out_dir
                out_dir.mkdir()
                self.events = [
                    command(0x11, b"", MODEL, 100, 1),
                    {
                        "state": "advertising_state",
                        "advertising": False,
                        "hiddenAfterSubscribe": True,
                        "hideAfterSubscribeConfigured": True,
                        "displaySubscribed": True,
                    },
                ]
                sessions.append(self)
                self.finished = False
                self.original_model = kwargs["original_model"]

            def start(self):
                calls.append("source_start")
                if (
                    json.loads((self.out_dir / "detector-state.json").read_text())
                    != MODEL
                ):
                    raise AssertionError("seed was not written before source launch")

            def release_after_idle(self, seconds, *, pump):
                return {"six_slot_ready": True}

            def wait_complete(self, *, timeout_s, pump):
                return {"complete": True}

            def finish(self, completed):
                calls.append("source_finish")
                self.finished = True
                result = {
                    "graceful_stop_confirmed": True,
                    "lifecycle_completed": completed,
                    "returncode": 0,
                    "errors": [],
                    "events": [
                        *self.events,
                        {"state": "stopping", "sessionTransportActive": True},
                        {"state": "stopped"},
                    ],
                }
                (self.out_dir / "behavior_replay_result.json").write_text(
                    json.dumps(result)
                )
                return result

        runner = SimpleNamespace(
            directory=root / "run",
            expected={},
            checks=[],
            replay=None,
            plan={},
            pump=Mock(),
            args=SimpleNamespace(
                android_serial="fixture-serial",
                adb=None,
                android_observation="observer",
                android_observer_apk_sha256="b" * 64,
                replay_executable="fixture-v1replay",
                detector_model=fixture["path"],
                detector_model_sha256=fixture["sha256"],
            ),
            journal=SimpleNamespace(
                value={
                    "baseline": {
                        "device": {"proxy_ble": True},
                        "obd": {"enabled": False},
                        "slots": {"enabled": False},
                    }
                }
            ),
            mode=Mock(return_value={"git": "fixture"}),
            status=Mock(return_value={"git": "fixture"}),
            observe_replay_target=Mock(),
        )
        runner.directory.mkdir()
        with (
            patch.object(recipe.AndroidDevice, "select", return_value=device),
            patch.object(recipe, "_identity", return_value={"fixture": True}),
            patch.object(
                recipe,
                "_prepare_awake",
                side_effect=lambda *a, **k: calls.append("awake"),
            ),
            patch.object(recipe, "_disconnected_main", return_value=True),
            patch.object(recipe, "Jbv1Driver", return_value=driver),
            patch.object(recipe, "Navigation", return_value=nav),
            patch.object(recipe, "Owner", return_value=owner) as factory,
            patch.object(recipe, "SixSlotReplaySession", Replay),
        ):
            try:
                recipe.run_sweep_writes(runner)
                error = None
            except BaseException as exc:
                error = exc
        owner.constructor_kwargs = factory.call_args.kwargs if factory.call_args else {}
        return runner, device, owner, sessions, calls, error

    def test_startup_launch_precedes_fresh_main_and_seed_precedes_source(self):
        with TemporaryDirectory() as directory:
            runner, device, owner, sessions, calls, error = self.execute(directory)
            self.assertIsNone(error)
            self.assertEqual(owner.constructor_kwargs.get("index_flag"), 0x80)
            self.assertEqual(calls[:3], ["awake", "launch", "snapshot"])
            self.assertLess(calls.index("restore"), calls.index("source_finish"))
            self.assertTrue(sessions[0].finished)
            self.assertEqual(sessions[0].original_model, MODEL)
            self.assertIsNone(runner.replay)
            self.assertEqual(
                {row["check"] for row in runner.checks}, set(recipe.CHECKS[:-1])
            )
            self.assertTrue(all(row["result"] == "PASS" for row in runner.checks))
            owner.cleanup_cache.assert_called_once()
            runner.observe_replay_target.assert_called_once()

    def test_failed_write_still_restores_finishes_and_cleans_independently(self):
        for cleanup_fails in (False, True):
            with (
                self.subTest(cleanup_fails=cleanup_fails),
                TemporaryDirectory() as directory,
            ):
                first = Incomplete("missing write readback")
                restore = (
                    Incomplete("missing restoration readback")
                    if cleanup_fails
                    else None
                )
                runner, device, owner, sessions, calls, error = self.execute(
                    directory, failure=first, restore_failure=restore
                )
                self.assertIs(error, first)
                owner.restore_live.assert_called_once()
                self.assertTrue(sessions[0].finished)
                owner.cleanup_cache.assert_called_once()
                self.assertTrue(any(row["result"] != "PASS" for row in runner.checks))
                runner.observe_replay_target.assert_called_once()

    def test_unknown_installed_version_refuses_before_awake_launch_and_source(self):
        with TemporaryDirectory() as directory:
            runner, device, owner, sessions, calls, error = self.execute(
                directory, version="2026.11.30"
            )
            self.assertIsInstance(error, Incomplete)
            self.assertEqual(calls, [])
            self.assertEqual(sessions, [])
            device.launch.assert_not_called()


if __name__ == "__main__":
    unittest.main()
