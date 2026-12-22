"""DriveSafe 3D, DriveSafe 3DHD and Ekin require a visible, unchecked IMF."""
import base64
from copy import deepcopy
import json
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import Mock, patch

from behavior_state import Incomplete
from jbv1_profile_contract import grade_profile_save
from jbv1_profile_editor import (
    CATALOG_ACTIVITY, GENERATED_KEY, ProfileNavigation, admit_sorter_inventory,
    read_profile_catalog, read_profile_editor,
)
from jbv1_profile_options import DRIVESAFE_3D, DRIVESAFE_3DHD, EKIN, IMF_OFF_OPTIONS
from jbv1_profiles import SAVE_TARGET, change_and_restore_option, profile_checks
from test_jbv1_profile_editor import catalog, find, snap
from test_jbv1_programming_contract import MODEL
from test_jbv1_redflex_halo import HaloFlow, fixture, halo_editor


ON_BYTES = {
    DRIVESAFE_3D: (127, 255, 255, 251, 255, 255),
    DRIVESAFE_3DHD: (127, 255, 255, 247, 255, 255),
    EKIN: (127, 255, 255, 191, 255, 255),
}
IMF = "cbIntersectionMgmtFilter"


def grade(data, option, model=MODEL):
    return grade_profile_save(
        *data[:4], original_model=model, baseline_event_index=1, receipt_deadline_ns=1300,
        workflow_deadline_ns=1400, save_target=SAVE_TARGET, observed_until_ns=1300, option=option,
    )


def editor_record(witness):
    return {"witness": witness, "fields": witness["fields"], "association_witness": None}


class SharedIMFOffOptionTests(unittest.TestCase):
    def test_inverse_mapping_preserves_other_bits_and_selects_the_write_check(self):
        self.assertCountEqual(IMF_OFF_OPTIONS, ON_BYTES)
        for option, before, after, check in (
            (DRIVESAFE_3D, 183, 179, "jbv1_profile_drivesafe_3d_write"),
            (DRIVESAFE_3DHD, 219, 211, "jbv1_profile_drivesafe_3dhd_write"),
            (EKIN, 219, 155, "jbv1_profile_ekin_write"),
        ):
            with self.subTest(option=option.key):
                on = list(ON_BYTES[option])
                self.assertEqual(option.target(MODEL["userBytes"], True), on)
                self.assertEqual(option.target(on, False), MODEL["userBytes"])
                original = [127, 218, 165, before, 203, 227]
                changed = option.target(original, True)
                self.assertEqual(changed, [127, 218, 165, after, 203, 227])
                self.assertEqual(option.target(changed, False), original)
                self.assertEqual(profile_checks(option)[1], check)

    def test_editor_requires_visible_unchecked_IMF_and_enabled_target(self):
        for option, on in ON_BYTES.items():
            for enabled, expected in ((False, MODEL["userBytes"]), (True, list(on))):
                with self.subTest(option=option.key, enabled=enabled):
                    fields = read_profile_editor(snap(halo_editor(enabled, option=option)), option=option)
                    self.assertIs(fields[option.field], enabled)
                    self.assertEqual(fields["user_bytes"], expected)
                    self.assertIs(fields["checked"][IMF], False)

            # A stored profile can leave the target enabled even with IMF checked.
            with self.subTest(option=option.key, imf_checked=True):
                raw = halo_editor(option=option)
                find(raw, IMF).set("checked", "true")
                self.assertEqual(find(raw, option.control).get("enabled"), "true")
                with self.assertRaisesRegex(Incomplete, "IMF-off"):
                    read_profile_editor(snap(raw), option=option)

            for target, key, value in (
                (IMF, "checked", "unknown"), (IMF, "text", ""),
                (IMF, "text", "Intersection Management Filter"), (IMF, "visible-to-user", "false"),
                (option.control, "enabled", "false"), (option.control, "text", ""), (option.control, "actions", ""),
            ):
                raw = halo_editor(option=option)
                find(raw, target).set(key, value)
                with self.subTest(option=option.key, target=target, key=key, value=value), self.assertRaises(Incomplete):
                    read_profile_editor(snap(raw), option=option)

    def test_save_requires_six_native_nodes_and_refuses_IMF_drift(self):
        for option in ON_BYTES:
            for staged in (False, True):
                with self.subTest(option=option.key, staged=staged):
                    driver = Mock()
                    nav = ProfileNavigation(driver, option=option)
                    fields = read_profile_editor(snap(halo_editor(True, option=option)), option=option)
                    if staged:
                        nav.stage_option(False)
                    nav.save(fields)
                    context = driver.semantic_click.call_args.kwargs["context"]
                    self.assertEqual([row.resource_id.rsplit("/", 1)[1] for row in context],
                                     ["etName", option.control, "rbV4", "rbUSA", "rbAdvLogic", IMF])
                    self.assertEqual(context[-1].text, "Intersection Mgmt Filter")
                    self.assertIs(context[-1].checked, False)
                    fields["checked"][IMF] = True
                    with self.assertRaises(Incomplete):
                        nav.save(fields)
                    self.assertEqual(driver.semantic_click.call_count, 2 if staged else 1)

    def test_write_and_query_in_both_directions(self):
        for option, on in ON_BYTES.items():
            with self.subTest(option=option.key):
                first = fixture(option=option, on_bytes=on)
                self.assertEqual(grade(first, option)["result"], "PASS")
                back = fixture(enabled=False, model=first[-1], offset=1000, sequence=4, tx=3, option=option, on_bytes=on)
                self.assertEqual(grade(back, option, first[-1])["result"], "PASS")

    def test_incomplete_context_or_wrong_readback_cannot_pass(self):
        for option, on in ON_BYTES.items():
            for fault in ("missing_IMF", "wrong_IMF", "wrong_caption", "no_reply", "foreign_byte"):
                with self.subTest(option=option.key, fault=fault):
                    data = fixture(option=option, on_bytes=on)
                    receipt = data[2]["control_receipt"]
                    payload = json.loads(base64.b64decode(receipt["request_target_base64"]))
                    if fault == "missing_IMF":
                        payload["context"].pop()
                        receipt["context_count"] = "5"
                    elif fault == "wrong_IMF":
                        payload["context"][-1]["selector"]["checked"] = True
                    elif fault == "wrong_caption":
                        payload["context"][-1]["selector"]["text"] = "IMF"
                    elif fault == "no_reply":
                        data[0].pop()
                    else:
                        data[0][4]["modelState"]["userBytes"][4] = 253
                    receipt["request_target_base64"] = base64.b64encode(json.dumps(payload).encode()).decode()
                    self.assertNotEqual(grade(data, option)["result"], "PASS")

    def test_owner_inverts_both_originals_then_restores_and_seals(self):
        for option, on in ON_BYTES.items():
            for original in (False, True):
                with self.subTest(option=option.key, original=original), TemporaryDirectory() as directory:
                    flow = HaloFlow(directory, original_enabled=original, option=option, on_bytes=on)
                    with patch("jbv1_profiles.time.monotonic_ns", side_effect=lambda: flow.now):
                        change_and_restore_option(flow.owner, flow.initial, editor_record(flow.off[1]))
                        flow.owner.restore()
                    targets = [row["target_user_bytes"] for row in flow.owner.data["intents"]]
                    self.assertEqual(targets, [MODEL["userBytes"] if original else list(on), flow.original["userBytes"]])
                    self.assertTrue(all(target[4] == 255 for target in targets))
                    saves = [args["context"] for label, _, args in flow.calls if label == "save_generated_profile"]
                    self.assertEqual(len(saves), 2)
                    for context in saves:
                        self.assertEqual(len(context), 6)
                        self.assertIs(context[-1].checked, False)
                    self.assertEqual(flow.owner.current(), flow.original)
                    self.assertEqual(flow.owner.data["restoration"], "verified")
                    self.assertEqual([row["result"] for row in flow.seal()], ["PASS", "PASS"])

    def test_future_target_tie_is_refused_for_both_original_states(self):
        for option, on in ON_BYTES.items():
            for original in (False, True):
                with self.subTest(option=option.key, original=original):
                    rows = read_profile_catalog(snap(catalog(), CATALOG_ACTIVITY))
                    entries = []
                    model = {**deepcopy(MODEL), "userBytes": list(on) if original else MODEL["userBytes"]}
                    for row in rows:
                        enabled = original if row["name"] == GENERATED_KEY else not original
                        raw = halo_editor(enabled, name=row["name"][:-3], option=option)
                        fields = read_profile_editor(snap(raw), option=option)
                        entries.append({"catalog_name": row["name"], "witness": {"fields": fields}})
                    with self.assertRaisesRegex(Incomplete, "target would create"):
                        admit_sorter_inventory(rows, entries, model, after_catalog=rows, option=option)

    def lost_save(self, directory, option):
        flow = HaloFlow(directory, lost_first=True, option=option, on_bytes=ON_BYTES[option])
        with self.assertRaises(Incomplete):
            flow.change(flow.initial, editor_record(flow.off[1]), True)
        return flow

    def test_lost_applied_save_restores_original_without_qualification(self):
        for option in ON_BYTES:
            with self.subTest(option=option.key), TemporaryDirectory() as directory:
                flow = self.lost_save(directory, option)
                with patch("jbv1_profiles.time.monotonic_ns", side_effect=lambda: flow.now):
                    flow.owner.restore()
                self.assertEqual(flow.owner.current(), MODEL)
                self.assertEqual(len(flow.calls), 4)
                self.assertEqual(flow.owner.data["intents"][0]["status"], "not_verified")
                with self.assertRaises(Incomplete):
                    flow.seal()

    def test_body_change_without_wire_change_only_preserves_the_original(self):
        for option, on in ON_BYTES.items():
            with self.subTest(option=option.key), TemporaryDirectory() as directory:
                flow = self.lost_save(directory, option)
                flow.runner.replay.events = deepcopy(flow.off[0][:4])
                flow.on = fixture(enabled=False, model=MODEL, offset=1000, sequence=2, tx=3, option=option, on_bytes=on)

                def reopened(label, **kwargs):
                    if label != "profile_preservation_read":
                        return flow.reopened(label, **kwargs)
                    final = flow.off[3][-1]
                    flow.driver.observations.append(final)
                    return {
                        "wire": deepcopy(flow.initial),
                        "editor": editor_record(final),
                        "catalog": {"fields": {"screen": "profiles_catalog", "catalog": flow.rows}},
                    }

                flow.nav.reopened = reopened
                with patch("jbv1_profiles.time.monotonic_ns", side_effect=lambda: flow.now), \
                        patch.object(flow.owner, "grade", side_effect=AssertionError("preservation cannot qualify a change")):
                    flow.owner.restore()
                last = flow.owner.data["intents"][-1]
                self.assertTrue(last["body_only_compensation"])
                self.assertEqual(last["status"], "preservation_verified")
                self.assertEqual(last["result"]["result"], "INCOMPLETE")
                self.assertEqual(flow.owner.current(), MODEL)
                self.assertEqual(len(flow.calls), 4)


if __name__ == "__main__":
    unittest.main()
