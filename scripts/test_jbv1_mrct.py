"""Independent inverse-MRCT literals through the existing native Save contract."""
import base64
from copy import deepcopy
from dataclasses import replace
from functools import partial
import json
import unittest
from unittest.mock import Mock

from behavior_state import Incomplete
from jbv1_profile_options import LASER, MRCT, PHOTO_VERIFIER, require_option, select_option
from jbv1_profile_editor import PACKAGE, ProfileNavigation, read_profile_editor
from jbv1_profile_contract import grade_profile_save
from jbv1_profiles import SAVE_TARGET, option_scope, profile_checks
from test_jbv1_controls import command
from test_jbv1_profile_editor import find, snap
from test_jbv1_programming_contract import MODEL
from test_jbv1_redflex_halo import fixture, halo_editor, inventory


mrct_editor = partial(halo_editor, option=MRCT)
mrct_fixture = partial(fixture, option=MRCT, on_bytes=(127, 255, 127, 255, 255, 255))


def grade(data, model=MODEL):
    return grade_profile_save(*data[:4], original_model=model, baseline_event_index=1,
        receipt_deadline_ns=300, workflow_deadline_ns=400, save_target=SAVE_TARGET, observed_until_ns=300, option=MRCT)


class MRCTTests(unittest.TestCase):
    def test_literal_mapping_and_inverse_scope_preserve_default_and_photo_identities(self):
        self.assertIs(select_option("mrct"), MRCT)
        self.assertEqual(MRCT.control, "cbMRCT")
        self.assertEqual(MRCT.caption, "MRCT")
        self.assertEqual(MRCT.target(MODEL["userBytes"], True), [127, 255, 127, 255, 255, 255])
        self.assertEqual(MRCT.target([127, 255, 127, 255, 255, 255], False), MODEL["userBytes"])
        self.assertEqual(profile_checks(MRCT)[1], "jbv1_profile_mrct_write")
        self.assertIn("Save/invert/original-return", option_scope(MRCT))
        self.assertIn("Save/invert/original-return", option_scope(PHOTO_VERIFIER))
        self.assertIn("Save/off/on", option_scope(LASER))
        for forged in (replace(MRCT, bit=6), replace(MRCT, control="cbKVerifier"), replace(MRCT, caption="")):
            with self.subTest(forged=forged), self.assertRaises(ValueError):
                require_option(forged)

    def test_actual_checkbox_projection_changes_only_byte2_bit7(self):
        for enabled, values in ((False, MODEL["userBytes"]), (True, [127, 255, 127, 255, 255, 255])):
            with self.subTest(enabled=enabled):
                actual = read_profile_editor(snap(mrct_editor(enabled)), option=MRCT)
                self.assertIs(actual["mrct_enabled"], enabled)
                self.assertEqual(actual["user_bytes"], values)

    def test_invalid_caption_disabled_missing_actions_or_duplicate_cannot_authorize_input(self):
        for key, value in (("text", ""), ("text", "Mrct"),
                           ("enabled", "false"), ("clickable", "false"), ("actions", "")):
            root = mrct_editor()
            find(root, "cbMRCT").set(key, value)
            with self.subTest(key=key, value=value), self.assertRaises(Incomplete):
                read_profile_editor(snap(root), option=MRCT)
        root = mrct_editor()
        root.append(deepcopy(find(root, "cbMRCT")))
        with self.assertRaises(Incomplete):
            read_profile_editor(snap(root), option=MRCT)

    def test_navigation_uses_MRCT_guard_and_same_five_positive_Save_nodes(self):
        driver = Mock()
        navigation = ProfileNavigation(driver, option=MRCT)
        navigation.stage_option(False)
        navigation.save(read_profile_editor(snap(mrct_editor(True)), option=MRCT))
        stage, save = driver.semantic_click.call_args_list
        self.assertEqual(stage.args[1].resource_id, PACKAGE + ":id/cbMRCT")
        self.assertEqual(stage.args[1].text, "MRCT")
        self.assertIs(stage.kwargs["expected_checked"], False)
        context = save.kwargs["context"]
        self.assertEqual([row.resource_id.rsplit("/", 1)[1] for row in context],
                         ["etName", "cbMRCT", "rbV4", "rbUSA", "rbAdvLogic"])
        self.assertIs(context[1].checked, True)

    def test_independent_six_byte_write_and_query_readback_grade_both_directions(self):
        changed = mrct_fixture()
        receipt = changed[2]["control_receipt"]
        self.assertEqual((receipt["context_count"], receipt["context_mode"]), ("5", "positive_context"))
        self.assertEqual(grade(changed)["result"], "PASS")
        self.assertEqual(grade(mrct_fixture(enabled=False, model=changed[-1]), changed[-1])["result"], "PASS")
        self.assertEqual(changed[-1]["userBytes"], [127, 255, 127, 255, 255, 255])

    def test_wrong_bit_or_substituted_Save_control_does_not_qualify(self):
        wrong = mrct_fixture()
        wrong_bytes = [127, 255, 191, 255, 255, 255]
        wrong_model = {**deepcopy(MODEL), "userBytes": wrong_bytes}
        wrong[0][4] = command(0x13, wrong_bytes, wrong_model, 205, 2)
        self.assertNotEqual(grade(wrong)["result"], "PASS")
        for control, caption, enabled in (("cbPhotoVerifier", "Photo Verifier", True),
                ("cbMRCT", "MRCT", False), ("cbMRCT", "Mrct", True)):
            data = mrct_fixture()
            receipt = data[2]["control_receipt"]
            payload = json.loads(base64.b64decode(receipt["request_target_base64"]))
            payload["context"][1]["selector"].update(resource_id=PACKAGE + ":id/" + control, text=caption, checked=enabled)
            receipt["request_target_base64"] = base64.b64encode(json.dumps(payload).encode()).decode()
            with self.subTest(control=control, caption=caption, enabled=enabled):
                self.assertNotEqual(grade(data)["result"], "PASS")

    def test_future_MRCT_target_collision_refuses_before_input(self):
        _, admitted = inventory(option=MRCT)
        self.assertEqual(admitted["target_normalized_key"], [125, 255, 127, 255, 255, 255])
        with self.assertRaises(Incomplete):
            inventory(True, option=MRCT)


if __name__ == "__main__":
    unittest.main()
