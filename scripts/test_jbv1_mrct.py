"""Independent inverse-MRCT literals through the existing native Save contract."""
import base64
from copy import deepcopy
from dataclasses import replace
import json
from types import SimpleNamespace
import unittest

from behavior_state import Incomplete
from jbv1_profile_options import LASER, MRCT, PHOTO_VERIFIER, require_option, select_option
from jbv1_profile_editor import (CATALOG_ACTIVITY, GENERATED_KEY, PACKAGE, ProfileNavigation,
    admit_sorter_inventory, read_profile_catalog, read_profile_editor)
from jbv1_profile_contract import grade_profile_save
from jbv1_profiles import SAVE_TARGET, option_scope, profile_checks
from test_jbv1_profile_editor import catalog, editor, find, snap
from test_jbv1_programming_contract import MODEL, action, observation, queued_reply, accepted_reply
from test_jbv1_controls import command


def mrct_editor(enabled=False, *, name="Unknown"):
    root = editor("Current")
    find(root, "etName").set("text", name)
    find(root, "cbMRCT").set("text", "MRCT")
    find(root, "cbMRCT").set("checked", str(enabled).lower())
    return root


def fixture(*, enabled=True, model=MODEL):
    # Literal byte-2 value is independent of the registry encoder under test.
    target = [127, 255, 127 if enabled else 255, 255, 255, 255]
    result = {**deepcopy(model), "userBytes": target}
    before_reply, returned = queued_reply(model["userBytes"], 120, 1), queued_reply(target, 245, 2)
    events = [{"state": "session_transport", "active": True}, command(0x11, (), model, 100, 1),
        before_reply, accepted_reply(before_reply, 130), command(0x13, target, result, 205, 2),
        command(0x11, (), result, 240, 3), returned, accepted_reply(returned, 250)]
    def native(label, when, value):
        row = observation(label, when, screen="programming")
        row["foreground_activity"] = PACKAGE + "/.V1SettingsActivity"
        row["fields"] = read_profile_editor(snap(mrct_editor(value)), option=MRCT)
        return row
    before, source, final = native("before", 160, not enabled), native("source", 180, enabled), native("final", 280, enabled)
    control = action(source, enabled)
    control["host_bounds_ns"] = [200, 210]
    description = {"package": PACKAGE, "resource-id": PACKAGE + ":id/btSave", "text": "SAVE",
        "content-desc": "", "class": "android.widget.Button", "bounds": "[10,20][110,80]"}
    context = [{"selector": {"package": PACKAGE, "resource_id": PACKAGE + ":id/" + suffix,
        "text": text, "visible": True, **({"checked": value} if value is not None else {})}}
        for suffix, text, value in (("etName", "Unknown", None), ("cbMRCT", "MRCT", enabled),
            ("rbV4", "Gen2 (v4.1)", True), ("rbUSA", "USA", True), ("rbAdvLogic", "Adv Logic", True))]
    receipt = control["control_receipt"]
    receipt.update(context_validated="true", context_count="5", context_mode="positive_context",
        request_target_base64=base64.b64encode(json.dumps({"path": [description], "selector": SAVE_TARGET,
            "target_steps": 0, "checkable_target": False, "context": context}).encode()).decode())
    for prefix in ("target_", "anchor_"):
        receipt.update({prefix + key.replace("-", "_"): value for key, value in description.items()})
    control["target"].update(resource_id=PACKAGE + ":id/btSave", text="SAVE")
    return events, before, control, [before, source, final], result


def grade(data, model=MODEL):
    return grade_profile_save(*data[:4], original_model=model, baseline_event_index=1,
        receipt_deadline_ns=300, workflow_deadline_ns=400, save_target=SAVE_TARGET, observed_until_ns=300, option=MRCT)


class MRCTTests(unittest.TestCase):
    def test_literal_mapping_and_inverse_scope_preserve_default_and_photo_identities(self):
        self.assertIs(select_option("mrct"), MRCT)
        self.assertEqual(MRCT.target(MODEL["userBytes"], True), [127, 255, 127, 255, 255, 255])
        self.assertEqual(MRCT.target([127, 255, 127, 255, 255, 255], False), MODEL["userBytes"])
        self.assertEqual(profile_checks(MRCT)[1], "jbv1_profile_mrct_write")
        self.assertEqual(profile_checks()[1], "jbv1_profile_laser_write")
        self.assertIn("Save/invert/original-return", option_scope(MRCT))
        self.assertIn("Save/invert/original-return", option_scope(PHOTO_VERIFIER))
        self.assertIn("Save/off/on", option_scope(LASER))
        for forged in (replace(MRCT, bit=6), replace(MRCT, control="cbKVerifier"), replace(MRCT, caption="")):
            with self.subTest(forged=forged), self.assertRaises(ValueError): require_option(forged)

    def test_actual_checkbox_projection_changes_only_byte2_bit7(self):
        for enabled, values in ((False, MODEL["userBytes"]), (True, [127, 255, 127, 255, 255, 255])):
            with self.subTest(enabled=enabled):
                actual = read_profile_editor(snap(mrct_editor(enabled)), option=MRCT)
                self.assertIs(actual["mrct_enabled"], enabled)
                self.assertEqual(actual["user_bytes"], values)

    def test_blank_wrong_caption_offscreen_disabled_or_duplicate_cannot_authorize_input(self):
        for key, value in (("text", ""), ("text", "Mrct"), ("visible-to-user", "false"),
                           ("enabled", "false"), ("clickable", "false"), ("actions", "")):
            root = mrct_editor(); find(root, "cbMRCT").set(key, value)
            with self.subTest(key=key), self.assertRaises(Incomplete): read_profile_editor(snap(root), option=MRCT)
        root = mrct_editor(); root.append(deepcopy(find(root, "cbMRCT")))
        with self.assertRaises(Incomplete): read_profile_editor(snap(root), option=MRCT)

    def test_navigation_uses_MRCT_guard_and_same_five_positive_Save_nodes(self):
        calls = []
        navigation = ProfileNavigation(SimpleNamespace(semantic_click=lambda *args, **kwargs: calls.append((args, kwargs))), option=MRCT)
        navigation.stage_option(False)
        navigation.save(read_profile_editor(snap(mrct_editor(True)), option=MRCT))
        self.assertEqual(calls[0][0][1].resource_id, PACKAGE + ":id/cbMRCT")
        self.assertEqual(calls[0][0][1].text, "MRCT")
        self.assertIs(calls[0][1]["expected_checked"], False)
        self.assertEqual([row.resource_id.rsplit("/", 1)[1] for row in calls[1][1]["context"]],
            ["etName", "cbMRCT", "rbV4", "rbUSA", "rbAdvLogic"])
        self.assertIs(calls[1][1]["context"][1].checked, True)

    def test_independent_six_byte_write_and_query_readback_grade_both_directions(self):
        changed = fixture()
        self.assertEqual(grade(changed)["result"], "PASS")
        self.assertEqual(grade(fixture(enabled=False, model=changed[-1]), changed[-1])["result"], "PASS")
        self.assertEqual(changed[-1]["userBytes"], [127, 255, 127, 255, 255, 255])

    def test_wrong_bit_or_substituted_Save_control_does_not_qualify(self):
        wrong = fixture()
        wrong_bytes = [127, 255, 191, 255, 255, 255]
        wrong_model = {**deepcopy(MODEL), "userBytes": wrong_bytes}
        wrong[0][4] = command(0x13, wrong_bytes, wrong_model, 205, 2)
        self.assertNotEqual(grade(wrong)["result"], "PASS")
        for control, caption, enabled in (("cbPhotoVerifier", "Photo Verifier", True),
                ("cbMRCT", "MRCT", False), ("cbMRCT", "Mrct", True)):
            data = fixture(); receipt = data[2]["control_receipt"]
            payload = json.loads(base64.b64decode(receipt["request_target_base64"]))
            payload["context"][1]["selector"].update(resource_id=PACKAGE + ":id/" + control, text=caption, checked=enabled)
            receipt["request_target_base64"] = base64.b64encode(json.dumps(payload).encode()).decode()
            with self.subTest(control=control, caption=caption): self.assertNotEqual(grade(data)["result"], "PASS")

    def test_future_MRCT_target_collision_refuses_before_input(self):
        rows = read_profile_catalog(snap(catalog(), CATALOG_ACTIVITY))
        for named_target in (False, True):
            entries = []
            for row in rows:
                root = mrct_editor(row["name"] != GENERATED_KEY and named_target, name=row["name"][:-3])
                if row["name"] != GENERATED_KEY and not named_target: find(root, "cbMemoLoud").set("checked", "false")
                entries.append({"catalog_name": row["name"], "witness": {"fields": read_profile_editor(snap(root), option=MRCT)}})
            if named_target:
                with self.assertRaises(Incomplete): admit_sorter_inventory(rows, entries, MODEL, after_catalog=rows, option=MRCT)
            else:
                admitted = admit_sorter_inventory(rows, entries, MODEL, after_catalog=rows, option=MRCT)
                self.assertEqual(admitted["target_normalized_key"], [125, 255, 127, 255, 255, 255])


if __name__ == "__main__": unittest.main()
