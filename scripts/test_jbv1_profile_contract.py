import base64
import json
import unittest
from copy import deepcopy

from jbv1_controls import _command_valid
from jbv1_profile_contract import CF_TARGET, grade_profile_save
from jbv1_profile_editor import PACKAGE, read_profile_editor
from test_jbv1_controls import command
from test_jbv1_profile_editor import editor, find, snap
from test_jbv1_programming_contract import (
    MODEL,
    accepted_reply,
    action,
    observation,
    queued_reply,
)

SAVE_TARGET = {"package": PACKAGE, "resource_id": PACKAGE+":id/btSave", "text": "SAVE",
               "class_name": "android.widget.Button", "visible": True}


def fixture(model=MODEL, value=False):
    target = deepcopy(model["userBytes"])
    target[0] = (target[0] | 8) if value else (target[0] & ~8)
    after_model = {**model, "userBytes": target}
    baseline = queued_reply(model["userBytes"], 120, 1)
    reply = queued_reply(target, 245, 2)
    events = [{"state": "session_transport", "active": True}, command(0x11, (), model, 100, 1),
              baseline, accepted_reply(baseline, 130), command(0x13, target, after_model, 205, 2),
              command(0x11, (), after_model, 240, 3), reply, accepted_reply(reply, 250)]
    def ui(name, when, payload):
        row = observation(name, when, screen="programming")
        row["foreground_activity"] = PACKAGE+"/.V1SettingsActivity"
        row["fields"] = {"screen": "programming", "profile_editor": True, "name": "Unknown",
                         "laser_enabled": bool(payload[0] & 8), "user_bytes": payload,
                         "profile_mode": 3, "sweep_association": "Current"}
        return row
    before, source, final = ui("baseline", 160, model["userBytes"]), ui("source", 180, target), ui("final", 280, target)
    control = action(source, value)
    description = {"package": PACKAGE, "resource-id": PACKAGE+":id/btSave", "text": "SAVE",
                   "content-desc": "", "class": "android.widget.Button", "bounds": "[10,20][110,80]"}
    context = [{"selector": {"package": PACKAGE, "resource_id": PACKAGE+":id/"+suffix,
                             "text": text, "visible": True, **({"checked": checked} if checked is not None else {})}}
               for suffix, text, checked in (("etName", "Unknown", None), ("cbLaser", "Laser", value),
                   ("rbV4", "Gen2 (v4.1)", True), ("rbUSA", "USA", True), ("rbAdvLogic", "Adv Logic", True))]
    receipt = control["control_receipt"]
    receipt.update(context_validated="true", context_count="5", context_mode="positive_context",
                   request_target_base64=base64.b64encode(json.dumps({"path": [description], "selector": SAVE_TARGET,
                       "target_steps": 0, "checkable_target": False, "context": context}).encode()).decode())
    for prefix in ("target_", "anchor_"):
        receipt.update({prefix+key.replace("-", "_"): val for key, val in description.items()})
    control["target"].update(resource_id=description["resource-id"], text="SAVE")
    return events, before, control, [before, source, final], after_model


def cf_action(source, value, when):
    result = action(source, value)
    target = {"package": PACKAGE, "resource-id": PACKAGE+":id/cbCustomFrequencies", "text": "",
              "content-desc": "", "class": "android.widget.CheckBox", "bounds": "[10,20][110,80]"}
    payload = {"path": [target], "selector": CF_TARGET, "target_steps": 0, "checkable_target": True, "guard": target}
    receipt = result["control_receipt"]
    receipt.update(request_target_base64=base64.b64encode(json.dumps(payload).encode()).decode(),
        target_role="checkable", target_checkable="true", expected_checked=not value, guard_checked=str(not value).lower())
    for prefix in ("target_", "anchor_"):
        receipt.update({prefix+key.replace("-", "_"): val for key, val in target.items()})
    result.update(host_bounds_ns=[when, when+10])
    result["target"].update(resource_id=target["resource-id"], text="")
    return result


def peeking_fixture():
    events, _, save, _, expected = fixture()
    events[4]["hostMonotonicNs"] = 505
    events[5]["hostMonotonicNs"] = 540
    events[6]["hostMonotonicNs"] = 545
    events[7]["hostMonotonicNs"] = 550
    events[7]["attemptedHostMonotonicNs"] = 549
    def ui(name, when, enabled, cf=False):
        root = editor("Current" if cf else None)
        find(root, "cbLaser").set("checked", str(enabled).lower())
        find(root, "cbCustomFrequencies").set("checked", str(cf).lower())
        row = observation(name, when, screen="programming")
        row["foreground_activity"] = PACKAGE+"/.V1SettingsActivity"
        row["fields"] = read_profile_editor(snap(root))
        return row
    pre = [ui("pre",160,True), ui("pre-revealed",200,True,True), ui("pre-restored",240,True)]
    staged = ui("source",480,False)
    post = [ui("post",560,False), ui("post-revealed",600,False,True), ui("post-restored",640,False)]
    save.update(host_bounds_ns=[500,510])
    save["raw_source"]["host_bounds_ns"] = staged["host_bounds_ns"]
    records = [*pre, staged, *post]
    return (events, pre[0], save, records, expected), {
        "association_witness": pre, "association_actions": [cf_action(pre[0],True,180),cf_action(pre[1],False,220)],
        "post_association_witness": post, "post_association_actions": [cf_action(post[0],True,580),cf_action(post[1],False,620)],
        "receipt_deadline_ns": 600, "workflow_deadline_ns": 800, "observed_until_ns": 700}


class ProfileContractTests(unittest.TestCase):
    def grade(self, data=None, *, model=MODEL, **kwargs):
        events, before, control, after, _ = fixture(model) if data is None else data
        options = {"original_model": model, "baseline_event_index": 1, "receipt_deadline_ns": 300,
                   "workflow_deadline_ns": 400, "save_target": SAVE_TARGET, "observed_until_ns": 400}
        options.update(kwargs)
        return grade_profile_save(events, before, control, after, **options)

    def test_literal_laser_full_bytes_and_fresh_editor(self):
        data = fixture()
        self.assertTrue(_command_valid(data[0][4], 0x13, bytes.fromhex("77FFFFFFFFFF")))
        proof = self.grade(data)
        self.assertEqual(proof["result"], "PASS", proof)
        self.assertFalse(proof["cold_restart_qualified"])
        self.assertFalse(proof["full_byte_app_database_restoration"])
        on = fixture(data[-1], True)
        self.assertEqual(self.grade(on, model=data[-1])["result"], "PASS")

    def test_only_canonical_unchanged_mode_is_permitted_under_save(self):
        data = fixture()
        data[0].insert(4, command(0x36, (3,), MODEL, 202, 2))
        data[0][5]["commandSequence"] = 3
        data[0][6]["commandSequence"] = 4
        self.assertEqual(self.grade(data)["result"], "PASS")
        for variant in ("wrong", "model", "rejected", "duplicate"):
            changed = deepcopy(data)
            if variant == "wrong": changed[0][4] = command(0x36, (1,), MODEL, 202, 2)
            elif variant == "model": changed[0][4]["modelState"]["mode"] = 119
            elif variant == "rejected": changed[0][4]["accepted"] = False
            else:
                changed[0].insert(5, command(0x36, (3,), MODEL, 203, 3))
                changed[0][6]["commandSequence"] = 4
                changed[0][7]["commandSequence"] = 5
            self.assertNotEqual(self.grade(changed)["result"], "PASS", variant)

    def test_unrelated_controls_or_sweep_writes_never_pass(self):
        for ident in (0x15, 0x18, 0x34, 0x39):
            changed = fixture()
            changed[0].insert(5, command(ident, (), changed[-1], 220, 3))
            changed[0][6]["commandSequence"] = 4
            self.assertEqual(self.grade(changed)["result"], "FAIL")

    def test_stale_missing_wrong_or_optimistic_editor_does_not_pass(self):
        for variation in ("stale", "wrong", "missing", "other_body", "other_helper", "retired"):
            changed = fixture()
            if variation == "stale": changed[3][-1]["host_bounds_ns"] = [248, 260]
            elif variation == "wrong": changed[3][-1]["fields"]["laser_enabled"] = True
            elif variation == "missing": changed[3].pop()
            elif variation == "other_body": changed[3][-1]["fields"]["sweep_association"] = "Other.G2"
            elif variation == "other_helper": changed[3][-1]["observer_apk_sha256"] = "c"*64
            else: changed[0].insert(6, {"state": "session_transport", "active": False})
            self.assertNotEqual(self.grade(changed)["result"], "PASS", variation)

    def test_selected_profile_must_be_bound_at_native_save(self):
        for variation in ("unvalidated", "other_name", "no_context", "wrong_checked", "other_target"):
            changed = fixture()
            receipt = changed[2]["control_receipt"]
            payload = json.loads(base64.b64decode(receipt["request_target_base64"]))
            if variation == "unvalidated": receipt["context_validated"] = "false"
            elif variation == "other_name": payload["context"][0]["selector"]["text"] = "Unrelated"
            elif variation == "no_context": payload["context"] = []
            elif variation == "wrong_checked": payload["context"][1]["selector"]["checked"] = True
            else: changed[2]["target"]["resource_id"] = PACKAGE+":id/tvX"
            receipt["request_target_base64"] = base64.b64encode(json.dumps(payload).encode()).decode()
            self.assertEqual(self.grade(changed)["result"], "INCOMPLETE", variation)

    def test_predeclared_receipt_and_workflow_clocks_do_not_extend(self):
        data = fixture()
        data[0][4]["hostMonotonicNs"] = 215
        self.assertEqual(self.grade(data, receipt_deadline_ns=214)["result"], "INCOMPLETE")
        self.assertNotEqual(self.grade(data, workflow_deadline_ns=279, receipt_deadline_ns=270)["result"], "PASS")
        data[0].append({"state": "detector_command", "hostMonotonicNs": 230})
        self.assertEqual(self.grade(data, event_end_index=8)["result"], "INCOMPLETE")

    def test_actual_cold_three_read_peeks_are_joined_without_expected_fill(self):
        data, options = peeking_fixture()
        self.assertEqual(data[1]["fields"]["sweep_association"], None)
        self.assertEqual(options["post_association_witness"][1]["fields"]["user_bytes"], [119,247,255,255,255,255])
        result = self.grade(data, **options)
        self.assertEqual(result["result"], "PASS", result)
        for variation in ("wrong_other_bit", "unreturned_peek", "unadmitted_action", "later_wrong_body"):
            changed, args = deepcopy((data, options))
            if variation == "wrong_other_bit":
                row=args["post_association_witness"][1]
                row["fields"]["checked"]["cbRearLaser"] = False
                row["fields"]["user_bytes"][1] &= ~4
            elif variation == "unreturned_peek": args["post_association_witness"].pop()
            elif variation == "unadmitted_action": args["post_association_actions"][0]["control_receipt"]["accepted"] = False
            else:
                row=deepcopy(args["post_association_witness"][-1]);row.update(source_id="later",host_bounds_ns=[670,680])
                row["fields"]["user_bytes"][0] &= ~2
                changed[3].append(row)
            self.assertNotEqual(self.grade(changed, **args)["result"], "PASS", variation)

    def test_unclocked_omitted_reply_and_retirement_never_pass(self):
        for event in ({"state":"session_transport","active":False}, {"state":"notification_accepted","hostMonotonicNs":None},
                      {"state":"notification_dropped","hostMonotonicNs":230}):
            data = fixture();data[0].append(event)
            self.assertEqual(self.grade(data,event_end_index=8)["result"],"INCOMPLETE")


if __name__ == "__main__":
    unittest.main()
