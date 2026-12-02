import unittest
import xml.etree.ElementTree as ET
from copy import deepcopy
from types import SimpleNamespace

from behavior_state import Incomplete
from jbv1_profile_editor import (
    CATALOG_ACTIVITY,
    CONTROL_IDS,
    EDITOR_ACTIVITY,
    GENERATED_KEY,
    PACKAGE,
    ProfileNavigation,
    admit_profile_baseline,
    admit_sorter_inventory,
    complete_association,
    read_profile_catalog,
    read_profile_editor,
    verify_profile_return,
    verify_sorter_inventory,
)


def node(parent, suffix="", **attrs):
    defaults = {"package": PACKAGE, "class": "android.widget.CheckBox", "resource-id": PACKAGE + ":id/" + suffix,
                "text": "", "bounds": "[0,0][20,20]", "checked": "false", "checkable": "true",
                "clickable": "true", "enabled": "true", "visible-to-user": "true", "actions": "16"}
    defaults.update(attrs)
    return ET.SubElement(parent, "node", defaults)


def editor(association=None):
    root = ET.Element("hierarchy")
    node(root, "etName", **{"class": "android.widget.EditText", "text": "Unknown", "checkable": "false"})
    node(root, "btSave", **{"class": "android.widget.Button", "text": "SAVE", "checkable": "false"})
    yes = {"rbV4", "rbUSA", "rbAdvLogic", "rbMvLever", "rbKaSensFull", "rbKSensOriginal", "rbXSensOriginal",
           "rbAutoMuteOff", "cbXBand", "cbKBand", "cbKaBand", "cbLaser", "cbKuBand", "cbMemoLoud",
           "cbKVerifier", "cbRearLaser", "cbFastLaserDetection", "cbStartupSequence", "cbRestingDisplay"}
    for control in CONTROL_IDS:
        node(root, control, checked="true" if control in yes else "false",
             **{"class": "android.widget.RadioButton" if control.startswith("rb") else "android.widget.CheckBox",
                "text": "Laser" if control == "cbLaser" else ""})
    if association is not None:
        spinner = node(root, "spSweepSet", **{"class": "android.widget.Spinner", "checkable": "false"})
        node(spinner, "", **{"class": "android.widget.TextView", "text": association, "checkable": "false"})
    return root


def catalog():
    root = ET.Element("hierarchy")
    table = node(root, "v1SettingsListTable", **{"class": "android.widget.TableLayout", "checkable": "false"})
    for values in (("Name", "Updated", "Pushed"), ("Example.G2", "2026-01-01 01:02:03", ""),
                   (GENERATED_KEY, "2026-01-02 01:02:03", "")):
        header = values[0] == "Name"
        row = node(table, "", **{"class": "android.widget.TableRow", "checkable": "false",
                   "clickable": "false" if header else "true", "long-clickable": "false" if header else "true"})
        for suffix, value in zip(("tvName", "tvUpdated", "tvPushed"), values):
            node(row, suffix, **{"class": "android.widget.TextView", "text": value, "checkable": "false"})
    return root


def snap(root, activity=EDITOR_ACTIVITY):
    return SimpleNamespace(raw_xml=ET.tostring(root, encoding="unicode"), foreground_activity=activity)


def find(root, suffix):
    return next(item for item in root.iter("node") if item.get("resource-id") == PACKAGE + ":id/" + suffix)


MODEL = {"v1Version": "4.1038", "mode": 56, "userBytes": [127, 255, 255, 255, 255, 255]}


class ProfileEditorTests(unittest.TestCase):
    def test_independent_complete_editor_and_laser_bit(self):
        source = editor("Current")
        fields = read_profile_editor(snap(source))
        self.assertEqual(fields["user_bytes"], [127, 255, 255, 255, 255, 255])
        self.assertEqual(fields["profile_mode"], 3)
        self.assertIs(fields["laser_enabled"], True)
        find(source, "cbLaser").set("checked", "false")
        changed = read_profile_editor(snap(source))
        self.assertEqual(changed["user_bytes"], [119, 255, 255, 255, 255, 255])
        self.assertIs(changed["laser_enabled"], False)

    def test_missing_duplicate_partial_or_hidden_target_cannot_authorize(self):
        for variation in ("missing", "duplicate", "partial", "hidden", "wrong_id", "wrong_activity"):
            with self.subTest(variation=variation):
                source = editor("Current")
                target = find(source, "cbLaser")
                activity = EDITOR_ACTIVITY
                if variation == "missing": source.remove(find(source, "cbRestingDisplay"))
                elif variation == "duplicate": source.append(deepcopy(target))
                elif variation == "partial": target.set("checked", "unknown")
                elif variation == "hidden": target.set("visible-to-user", "false")
                elif variation == "wrong_id": target.set("resource-id", "android:id/cbLaser")
                else: activity = CATALOG_ACTIVITY
                with self.assertRaises(Incomplete): read_profile_editor(snap(source, activity))

    def test_offscreen_values_remain_actual_logical_values(self):
        source = editor("Current")
        find(source, "cbMemoLoud").set("visible-to-user", "false")
        find(source, "cbMemoLoud").set("bounds", "[10,1400][100,1340]")
        result = read_profile_editor(snap(source))
        self.assertIs(result["visible_controls"]["cbMemoLoud"], False)
        self.assertEqual(result["user_bytes"], MODEL["userBytes"])

    def test_radio_and_generation_ambiguity_rejected(self):
        for control in ("rbLogic", "rbV3", "rbEuro", "rbMvZero", "rbKSensFull"):
            with self.subTest(control=control):
                source = editor("Current")
                find(source, control).set("checked", "true")
                with self.assertRaises(Incomplete): read_profile_editor(snap(source))

    def test_hidden_association_not_inferred(self):
        fields = read_profile_editor(snap(editor()))
        self.assertIsNone(fields["sweep_association"])
        with self.assertRaises(Incomplete):
            admit_profile_baseline(read_profile_catalog(snap(catalog(), CATALOG_ACTIVITY)), fields, MODEL)

    def test_unsaved_association_reveal_must_restore_all_values(self):
        before = read_profile_editor(snap(editor()))
        raw = editor("Current")
        find(raw, "cbCustomFrequencies").set("checked", "true")
        revealed = read_profile_editor(snap(raw))
        joined = complete_association(before, revealed, deepcopy(before))
        self.assertEqual(joined["sweep_association"], "Current")
        self.assertEqual(joined["user_bytes"], MODEL["userBytes"])
        for field in ("cbLaser", "cbRearLaser", "cbXBand"):
            altered = deepcopy(revealed)
            altered["checked"][field] = not altered["checked"][field]
            with self.assertRaises(Incomplete): complete_association(before, altered, before)

    def test_original_unrepresentable_or_conflicting_body_refused(self):
        rows = read_profile_catalog(snap(catalog(), CATALOG_ACTIVITY))
        fields = read_profile_editor(snap(editor("Current")))
        for changes in ({"userBytes": [127, 255, 255, 255, 255, 254]}, {"mode": 119}, {"v1Version": "4.1039"}):
            with self.subTest(changes=changes), self.assertRaises(Incomplete):
                admit_profile_baseline(rows, fields, {**MODEL, **changes})

    def test_logical_original_return_and_owned_metadata_scope(self):
        rows = read_profile_catalog(snap(catalog(), CATALOG_ACTIVITY))
        fields = read_profile_editor(snap(editor("Current")))
        baseline = admit_profile_baseline(rows, fields, MODEL)
        returned = deepcopy(rows)
        returned[-1].update(updated="2026-02-02 01:02:03", pushed="2026-02-02 01:02:03")
        proof = verify_profile_return(baseline, returned, fields)
        self.assertEqual(proof["status"], "PASS")
        self.assertIs(proof["full_byte_app_database_restoration"], False)
        self.assertIs(proof["generated_metadata_changed"], True)
        changed = deepcopy(returned)
        changed[0]["updated"] = "2026-02-02 01:02:03"
        with self.assertRaises(Incomplete): verify_profile_return(baseline, changed, fields)
        changed = deepcopy(fields)
        changed["sweep_association"] = "Other.G2"
        with self.assertRaises(Incomplete): verify_profile_return(baseline, returned, changed)

    def test_catalog_hidden_duplicate_or_partial_rows_rejected(self):
        for variation in ("hidden", "duplicate", "timestamp"):
            source = catalog()
            names = [item for item in source.iter("node") if item.get("resource-id") == PACKAGE+":id/tvName"]
            if variation == "hidden": names[-1].set("visible-to-user", "false")
            elif variation == "duplicate": names[-1].set("text", names[-2].get("text"))
            else: find(source, "tvUpdated").set("text", "partial")
            with self.assertRaises(Incomplete): read_profile_catalog(snap(source, CATALOG_ACTIVITY))

    def test_navigation_uses_actual_native_checkbox_and_explicit_save(self):
        calls = []
        driver = SimpleNamespace(semantic_click=lambda *args, **kwargs: calls.append((args, kwargs)))
        nav = ProfileNavigation(driver)
        nav.open_generated()
        nav.stage_laser(True)
        fields = read_profile_editor(snap(editor("Current")))
        fields["laser_enabled"] = False
        nav.save(fields)
        self.assertEqual(len(calls), 3)
        self.assertIs(calls[1][1]["expected_checked"], True)
        self.assertIs(calls[1][1]["checkable_target"], True)
        self.assertEqual(calls[2][0][1].text, "SAVE")
        self.assertEqual(len(calls[2][1]["context"]), 5)
        self.assertEqual(calls[2][1]["context"][0].text, "Unknown")
        self.assertIs(calls[2][1]["context"][1].checked, False)

    def test_sorter_gate_is_pairwise_mode_free_and_masks_euro_k_exception(self):
        rows = [{"name": "OnlyGen1", "updated": "2026-01-01 01:02:03", "pushed": ""},
                *read_profile_catalog(snap(catalog(), CATALOG_ACTIVITY))]
        original = read_profile_editor(snap(editor("Current")))
        other = deepcopy(original)
        other["name"] = "Example"
        other["user_bytes"][0] &= ~1
        entries = [{"catalog_name": "Example.G2", "witness": {"fields": other}},
                   {"catalog_name": "Unknown.G2", "witness": {"fields": original}}]
        proof = admit_sorter_inventory(rows, entries, MODEL, after_catalog=rows)
        self.assertEqual(verify_sorter_inventory(proof, proof)["result"], "PASS")
        self.assertFalse(proof["pushed_profile_value_restored"])
        for duplicate in (MODEL["userBytes"], [125,255,255,255,255,255], [119,255,255,255,255,255]):
            changed = deepcopy(entries)
            changed[0]["witness"]["fields"].update(user_bytes=duplicate, profile_mode=1)
            with self.assertRaises(Incomplete): admit_sorter_inventory(rows, changed, MODEL, after_catalog=rows)
        changed_rows = deepcopy(rows);changed_rows[1]["updated"] = "2026-02-01 01:02:03"
        with self.assertRaises(Incomplete): admit_sorter_inventory(rows, entries, MODEL, after_catalog=changed_rows)
        with self.assertRaises(Incomplete): admit_sorter_inventory(rows, entries[:1], MODEL, after_catalog=rows)
        changed = deepcopy(proof);changed["bodies"]["Example.G2"]["profile_mode"] = 2
        with self.assertRaises(Incomplete): verify_sorter_inventory(proof, changed)

    def test_sorter_only_generated_gen2_needs_no_hand_populated_other_profiles(self):
        original=read_profile_editor(snap(editor("Current")))
        row={"name":"Unknown.G2","updated":"2026-01-01 01:02:03","pushed":""}
        entries=[{"catalog_name":"Unknown.G2","witness":{"fields":original}}]
        proof=admit_sorter_inventory([row],entries,MODEL,after_catalog=[row])
        self.assertEqual(proof["normalized_keys"],[[125,255,255,255,255,255]])
        rows=[{"name":"Gen1A"},{"name":"Gen1B"},row]
        with self.assertRaises(Incomplete):admit_sorter_inventory(rows,entries,MODEL,after_catalog=rows)


if __name__ == "__main__":
    unittest.main()
