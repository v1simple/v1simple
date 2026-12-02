"""Independent six-slot protocol fixtures and adversarial sweep-write joins."""

import base64
import json
import os
import sys
import unittest
from copy import deepcopy
from pathlib import Path

REPO = Path(os.environ.get("V1SIMPLE_TEST_REPO", Path(__file__).resolve().parents[1]))
sys.path[:0] = [
    str(Path(__file__).resolve().parent / "bench"),
    str(REPO / "scripts"),
    str(REPO / "scripts/bench"),
]
import jbv1_sweep_write_contract as subject
from test_jbv1_controls import command
from test_jbv1_programming_contract import MODEL as TWO_SLOT
from test_jbv1_programming_contract import accepted_reply, observation
from test_jbv1_programming_contract import action as native_action
from test_jbv1_sweep_contract import response

MODEL = deepcopy(TWO_SLOT)
MODEL["sweepDefinitions"] += [
    {"index": i, "lowerMHz": 0, "upperMHz": 0} for i in range(2, 6)
]
TARGET = {
    "package": subject.PACKAGE,
    "resource_id": subject.PACKAGE + ":id/btSave",
    "text": "Save",
    "class_name": "android.widget.Button",
    "visible": True,
}


def payload(row, commit=False):
    return [
        row["index"] | (0x40 if commit else 0),
        row["upperMHz"] >> 8,
        row["upperMHz"] & 255,
        row["lowerMHz"] >> 8,
        row["lowerMHz"] & 255,
    ]


def definitions(events, table, *, when, tx):
    for index, value in enumerate(table):
        request = response(
            0x17, [0x80 | index, *payload(value)[1:]], when + index * 3, tx + index
        )
        events.extend([request, accepted_reply(request, when + index * 3 + 1)])


def make_case(model=MODEL, wanted=None, *, offset=0, sequence=0, tx=0, prefix="one"):
    target = subject.sweep_write_target(model) if wanted is None else deepcopy(wanted)
    changed = {**deepcopy(model), "sweepDefinitions": target}
    events = [
        {"state": "session_transport", "active": True},
        command(0x19, (), model, offset + 100, sequence + 1),
    ]
    maximum = response(0x20, [5], offset + 110, tx + 1)
    events.extend(
        [
            maximum,
            accepted_reply(maximum, offset + 111),
            command(0x16, (), model, offset + 120, sequence + 2),
        ]
    )
    definitions(events, model["sweepDefinitions"], when=offset + 130, tx=tx + 2)
    before = observation(prefix + "-before", offset + 160)
    before["fields"].update(mode="L", programming_profile_label="Unknown")
    source = observation(prefix + "-save-source", offset + 180, screen="sweep_editor")
    action = native_action(source, True)
    action["host_bounds_ns"] = [offset + 200, offset + 210]
    data = json.loads(
        base64.b64decode(action["control_receipt"]["request_target_base64"])
    )
    data["selector"] = TARGET
    data["path"][0].update(
        {
            "resource-id": TARGET["resource_id"],
            "text": "Save",
            "class": "android.widget.Button",
        }
    )
    for kind in ("target_", "anchor_"):
        action["control_receipt"].update(
            {kind + k.replace("-", "_"): v for k, v in data["path"][0].items()}
        )
    action["control_receipt"]["request_target_base64"] = base64.b64encode(
        json.dumps(data).encode()
    ).decode()
    action["target"].update(resource_id=TARGET["resource_id"], text="Save")
    for i, value in enumerate(target):
        events.append(
            command(
                0x15,
                payload(value, commit=i == 5),
                changed if i == 5 else model,
                offset + 220 + i,
                sequence + 3 + i,
            )
        )
    commit = response(0x21, [0], offset + 230, tx + 8)
    events.extend(
        [
            commit,
            accepted_reply(commit, offset + 231),
            command(0x16, (), changed, offset + 240, sequence + 9),
        ]
    )
    definitions(events, target, when=offset + 250, tx=tx + 9)
    witness = observation(prefix + "-readback", offset + 280, screen="current_sweeps")
    witness["fields"]["current_sweeps"] = deepcopy(target)
    return events, before, action, [before, source, witness], changed


def replace_reply(events, pid, data, *, last=True):
    requests = [
        i
        for i, e in enumerate(events)
        if e.get("state") == "notification_requested" and subject._pid(e) == pid
    ]
    index = requests[-1 if last else 0]
    old = events[index]
    new = response(pid, data, old["hostMonotonicNs"], old["globalTxSequence"])
    events[index] = new
    for i, e in enumerate(events):
        if (
            e.get("state") == "notification_accepted"
            and e.get("globalTxSequence") == old["globalTxSequence"]
        ):
            events[i] = accepted_reply(new, e["hostMonotonicNs"])
    return index


class SweepWriteTests(unittest.TestCase):
    def grade(
        self,
        case=None,
        *,
        model=MODEL,
        end=None,
        close=300,
        deadline=400,
        baseline=1,
        index_flag=0,
    ):
        events, before, action, after, changed = case or make_case(model)
        return subject.grade_sweep_write(
            events,
            before,
            action,
            after,
            original_model=model,
            expected_sweeps=changed["sweepDefinitions"],
            baseline_event_index=baseline,
            deadline_ns=deadline,
            input_target=TARGET,
            event_end_index=end,
            observed_until_ns=close,
            index_flag=index_flag,
        )

    def test_literal_vectors_complete_batch_commit_readback_and_disabled_slots(self):
        case = make_case()
        events = case[0]
        writes = [row for row in events if row.get("commandID") == 0x15]
        self.assertEqual(writes[0]["commandHex"], "AADAE61506005E565DF288AB")
        self.assertEqual(writes[1]["commandHex"], "AADAE615060185FC8534C0AB")
        self.assertEqual(writes[-1]["commandHex"], "AADAE615064500000000CAAB")
        self.assertIn("AAD6EA20020591AB", [e.get("payloadHex") for e in events])
        self.assertIn("AAD6EA2102008DAB", [e.get("payloadHex") for e in events])
        report = self.grade(case)
        self.assertEqual(report["result"], "PASS", report.get("reason"))
        self.assertEqual(len(report["upstream_writes"]), 6)
        self.assertEqual(len(report["sweep_readbacks"]), 6)
        self.assertEqual(
            [x["data"][0] & 0x3F for x in report["sweep_readbacks"]], list(range(6))
        )
        self.assertFalse(report["app_catalog_preservation_qualified"])
        self.assertFalse(report["physical_detector_calibration_qualified"])
        self.assertTrue(all(e["modelState"] == MODEL for e in writes[:-1]))

    def test_restoration_uses_same_contract_and_preserves_full_original_model(self):
        first = make_case()
        changed = first[4]
        second = make_case(
            changed,
            MODEL["sweepDefinitions"],
            offset=500,
            sequence=9,
            tx=14,
            prefix="restore",
        )
        start = len(first[0]) + 1
        second = (first[0] + second[0], *second[1:])
        report = self.grade(
            second, model=changed, baseline=start, close=800, deadline=900
        )
        self.assertEqual(report["result"], "PASS", report.get("reason"))
        self.assertEqual(second[4], MODEL)
        self.assertEqual(report["expected_sweeps"], MODEL["sweepDefinitions"])

    def test_target_refuses_nonowned_edges_omitted_unused_slots_and_invalid_sections(
        self,
    ):
        for cause in (
            "unchanged",
            "k",
            "other_ka_edge",
            "missing",
            "typed_bool",
            "partial_zero",
            "cross_section",
        ):
            target = subject.sweep_write_target(MODEL)
            if cause == "unchanged":
                target = deepcopy(MODEL["sweepDefinitions"])
            elif cause == "k":
                target[0]["upperMHz"] += 1
            elif cause == "other_ka_edge":
                target[1]["lowerMHz"] += 1
            elif cause == "missing":
                target.pop()
            elif cause == "typed_bool":
                target[5]["lowerMHz"] = False
            elif cause == "partial_zero":
                target[4]["upperMHz"] = 1
            else:
                target[1]["upperMHz"] = 36001
            with self.subTest(cause=cause), self.assertRaises(ValueError):
                subject._target(MODEL, target)
        with self.assertRaises(ValueError):
            subject.sweep_write_target(TWO_SLOT)

    def test_duplicate_missing_wrong_order_early_commit_and_rejected_writes_never_pass(
        self,
    ):
        for cause in (
            "missing",
            "duplicate",
            "order",
            "early_commit",
            "rejected",
            "bad_checksum",
        ):
            case = make_case()
            writes = [i for i, e in enumerate(case[0]) if e.get("commandID") == 0x15]
            if cause == "missing":
                case[0].pop(writes[2])
            elif cause == "duplicate":
                case[0].insert(writes[1], deepcopy(case[0][writes[0]]))
            else:
                i = writes[0]
                row = case[0][i]
                data = bytes.fromhex(row["payloadHex"])
                if cause == "order":
                    data = bytes((1, *data[1:]))
                elif cause == "early_commit":
                    data = bytes((data[0] | 0x40, *data[1:]))
                updated = command(
                    0x15,
                    data,
                    row["modelState"],
                    row["hostMonotonicNs"],
                    row["commandSequence"],
                )
                if cause == "rejected":
                    updated["accepted"] = False
                if cause == "bad_checksum":
                    updated["commandHex"] = updated["commandHex"][:-4] + "00AB"
                case[0][i] = updated
            with self.subTest(cause=cause):
                self.assertNotEqual(self.grade(case)["result"], "PASS")

    def test_accepted_write_and_optimistic_ui_without_commit_or_fresh_full_read_cannot_pass(
        self,
    ):
        for cause in (
            "commit",
            "post_query",
            "slot",
            "unused_slot",
            "acceptance",
            "early_query",
            "old_ui",
        ):
            case = make_case()
            if cause == "commit":
                case[0][:] = [e for e in case[0] if subject._pid(e) != 0x21]
            elif cause == "post_query":
                case[0][:] = [
                    e
                    for e in case[0]
                    if not (e.get("commandID") == 0x16 and e["hostMonotonicNs"] == 240)
                ]
            elif cause in ("slot", "unused_slot"):
                slot = 1 if cause == "slot" else 5
                case[0][:] = [
                    e
                    for e in case[0]
                    if not (
                        subject._pid(e) == 0x17
                        and type(e.get("hostMonotonicNs")) is int
                        and e["hostMonotonicNs"] > 240
                        and bytes.fromhex(e["payloadHex"])[5] & 0x3F == slot
                    )
                ]
            elif cause == "acceptance":
                case[0][:] = [
                    e
                    for e in case[0]
                    if not (
                        e.get("state") == "notification_accepted"
                        and subject._pid(e) == 0x21
                    )
                ]
            elif cause == "early_query":
                next(
                    e
                    for e in case[0]
                    if e.get("commandID") == 0x16 and e["hostMonotonicNs"] == 240
                )["hostMonotonicNs"] = 230
            else:
                case[3][-1]["host_bounds_ns"] = [250, 260]
            with self.subTest(cause=cause):
                self.assertNotEqual(self.grade(case)["result"], "PASS")

    def test_nonzero_commit_wrong_max_and_wrong_or_malformed_returned_slot_refuse(self):
        for cause in (
            "nonzero",
            "max",
            "used_edge",
            "unused_edge",
            "destination",
            "checksum",
        ):
            case = make_case()
            if cause == "nonzero":
                replace_reply(case[0], 0x21, [2])
            elif cause == "max":
                replace_reply(case[0], 0x20, [1])
            elif cause == "used_edge":
                replace_reply(case[0], 0x17, [0x85, 0, 0, 0, 1])
            elif cause == "unused_edge":
                replace_reply(case[0], 0x17, [0x85, 0, 1, 0, 0])
            else:
                row = next(
                    e
                    for e in case[0]
                    if subject._pid(e) == 0x21
                    and e["state"] == "notification_requested"
                )
                raw = bytearray.fromhex(row["payloadHex"])
                raw[1 if cause == "destination" else -2] ^= 1
                row["payloadHex"] = raw.hex()
            with self.subTest(cause=cause):
                self.assertNotEqual(self.grade(case)["result"], "PASS")

    def test_nonowned_state_change_and_early_active_table_change_are_failures(self):
        for key in ("userBytes", "savedMainVolume", "mode", "sweepDefinitions"):
            case = make_case()
            row = next(e for e in case[0] if e.get("commandID") == 0x15)
            if key == "userBytes":
                row["modelState"][key][2] ^= 1
            elif key == "sweepDefinitions":
                row["modelState"][key] = deepcopy(case[4]["sweepDefinitions"])
            else:
                row["modelState"][key] ^= 1
            with self.subTest(key=key):
                self.assertEqual(self.grade(case)["result"], "FAIL")

    def test_actual_native_identity_target_and_fresh_app_values_are_required(self):
        for cause in (
            "receipt",
            "selector",
            "helper",
            "boot",
            "wrong_ui",
            "unknown_ui",
        ):
            case = make_case()
            if cause == "receipt":
                case[2]["control_receipt"]["accepted"] = False
            elif cause == "selector":
                case[2]["control_receipt"]["target_resource_id"] = "other"
            elif cause == "helper":
                case[3][-1]["observer_apk_sha256"] = "c" * 64
            elif cause == "boot":
                case[3][-1]["boot_id"] = "other"
            elif cause == "wrong_ui":
                case[3][-1]["fields"]["current_sweeps"][1]["upperMHz"] = 34200
            else:
                case[3][-1]["fields"].pop("current_sweeps")
            with self.subTest(cause=cause):
                self.assertNotEqual(self.grade(case)["result"], "PASS")

    def test_epoch_clock_prefix_and_cross_cohort_queue_identity_guards(self):
        for cause in (
            "generation",
            "sequence",
            "unknown_clock",
            "retirement",
            "cut",
            "reused_tx",
            "deadline",
            "late_acceptance",
        ):
            case = make_case()
            kwargs = {}
            row = next(e for e in case[0] if e.get("commandID") == 0x15)
            if cause == "generation":
                row["transportGeneration"] = 2
            elif cause == "sequence":
                row["commandSequence"] += 2
            elif cause == "unknown_clock":
                row["hostMonotonicNs"] = None
            elif cause == "retirement":
                case[0].append({"state": "session_transport", "active": False})
            elif cause == "cut":
                kwargs["end"] = len(case[0]) - 1
            elif cause == "reused_tx":
                for e in case[0]:
                    if subject._pid(e) == 0x21:
                        e["globalTxSequence"] = 7
            elif cause == "deadline":
                kwargs.update(close=235, deadline=235)
            else:
                next(
                    e
                    for e in case[0]
                    if subject._pid(e) == 0x21 and e["state"] == "notification_accepted"
                )["hostMonotonicNs"] = 401
            with self.subTest(cause=cause):
                self.assertNotEqual(self.grade(case, **kwargs)["result"], "PASS")

    def test_later_wrong_reply_is_not_hidden_by_an_earlier_correct_complete_read(self):
        case = make_case()
        bad = response(0x17, [0x81, 0x85, 0x98, 0x85, 0x34], 290, 15)
        case[0].extend([bad, accepted_reply(bad, 291)])
        self.assertEqual(self.grade(case)["result"], "FAIL")

    def test_rejected_maximum_and_busy_definitions_need_real_later_retry(self):
        for request_id, rejection_id in ((0x19, 0x65), (0x16, 0x66)):
            case = make_case()
            events = case[0]
            at = next(
                i for i, e in enumerate(events) if e.get("commandID") == request_id
            )
            query = events[at]
            tx = next(
                e["globalTxSequence"]
                for e in events[at + 1 :]
                if e.get("state") == "notification_requested"
            )
            for e in events[at + 1 :]:
                if e.get("state") == "detector_command":
                    e["commandSequence"] += 1
                if "globalTxSequence" in e:
                    e["globalTxSequence"] += 1
            when = query["hostMonotonicNs"]
            rejection = response(rejection_id, [request_id], when + 1, tx)
            retry = command(
                request_id, (), MODEL, when + 5, query["commandSequence"] + 1
            )
            events[at + 1 : at + 1] = [
                rejection,
                accepted_reply(rejection, when + 2),
                retry,
            ]
            with self.subTest(request=request_id):
                self.assertEqual(self.grade(case)["result"], "PASS")
            events.remove(retry)
            with self.subTest(missing_retry=request_id):
                self.assertNotEqual(self.grade(case)["result"], "PASS")

    def test_historical_zero_and_installed_sdk80_are_distinct_literal_variants(self):
        case = make_case()
        for index, row in enumerate(case[0]):
            if row.get("commandID") == 0x15:
                data = bytearray.fromhex(row["payloadHex"])
                data[0] |= 0x80
                case[0][index] = command(
                    0x15,
                    data,
                    row["modelState"],
                    row["hostMonotonicNs"],
                    row["commandSequence"],
                )
        self.assertEqual(self.grade(case)["result"], "FAIL")
        corrected = self.grade(case, index_flag=0x80)
        self.assertEqual(corrected["result"], "PASS", corrected.get("reason"))
        self.assertEqual(corrected["index_flag"], 0x80)
        writes = [r for r in case[0] if r.get("commandID") == 0x15]
        self.assertEqual(
            [r["payloadHex"] for r in writes],
            [
                "805E565DF2",
                "8185FC8534",
                "8200000000",
                "8300000000",
                "8400000000",
                "C500000000",
            ],
        )

    def test_sdk_flag_is_explicit_and_mixed_flag_or_early_commit_cannot_be_hidden(self):
        for flag in (True, 1, 0x40, 0xC0):
            with self.subTest(flag=flag), self.assertRaises(ValueError):
                self.grade(index_flag=flag)
        self.assertNotEqual(self.grade(index_flag=0x80)["result"], "PASS")
        for cause in ("mixed", "early", "final"):
            case = make_case()
            for index, row in enumerate(case[0]):
                if row.get("commandID") == 0x15:
                    data = bytearray.fromhex(row["payloadHex"])
                    data[0] |= 0x80
                    if cause == "mixed" and data[0] & 0x3F == 3:
                        data[0] &= ~0x80
                    if cause == "early" and data[0] & 0x3F == 2:
                        data[0] |= 0x40
                    if cause == "final" and data[0] & 0x3F == 5:
                        data[0] &= ~0x40
                    case[0][index] = command(
                        0x15,
                        data,
                        row["modelState"],
                        row["hostMonotonicNs"],
                        row["commandSequence"],
                    )
            with self.subTest(cause=cause):
                self.assertNotEqual(self.grade(case, index_flag=0x80)["result"], "PASS")

    def test_sdk80_original_save_from_modified_cf_on_state_uses_full_reverse_readback(
        self,
    ):
        model = deepcopy(MODEL)
        model["userBytes"][1] &= ~8
        model["sweepDefinitions"][1]["upperMHz"] = 34300
        case = make_case(model, wanted=MODEL["sweepDefinitions"])
        for index, row in enumerate(case[0]):
            if row.get("commandID") == 0x15:
                data = bytearray.fromhex(row["payloadHex"])
                data[0] |= 0x80
                case[0][index] = command(
                    0x15,
                    data,
                    row["modelState"],
                    row["hostMonotonicNs"],
                    row["commandSequence"],
                )
        report = self.grade(case, model=model, index_flag=0x80)
        self.assertEqual(report["result"], "PASS", report.get("reason"))
        self.assertEqual(report["expected_sweeps"], MODEL["sweepDefinitions"])
        for key in (
            "userBytes",
            "mainVolume",
            "mutedVolume",
            "savedMainVolume",
            "savedMutedVolume",
            "mode",
        ):
            self.assertEqual(case[-1][key], model[key])

    def test_fresh_definitions_query_cannot_precede_commit_acceptance_at_equal_clock(
        self,
    ):
        case = make_case()
        events = case[0]
        acceptance = next(
            e
            for e in events
            if e.get("state") == "notification_accepted" and subject._pid(e) == 0x21
        )
        query = next(
            e
            for e in events
            if e.get("commandID") == 0x16 and e["hostMonotonicNs"] == 240
        )
        query["hostMonotonicNs"] = acceptance["hostMonotonicNs"]
        events.remove(query)
        events.insert(events.index(acceptance), query)
        self.assertEqual(self.grade(case)["result"], "INCOMPLETE")

    def test_boolean_zero_in_ui_and_source_field_error_do_not_supply_evidence(self):
        case = make_case()
        case[3][-1]["fields"]["current_sweeps"][5]["lowerMHz"] = False
        self.assertEqual(self.grade(case)["result"], "INCOMPLETE")
        case = make_case()
        case[1]["field_errors"] = {"device_generation": "duplicate"}
        self.assertEqual(self.grade(case)["result"], "INCOMPLETE")

    def test_complete_final_source_does_not_hide_unclocked_retirement_or_omitted_callback(
        self,
    ):
        for cause in (
            "retirement",
            "unknown_callback",
            "observed_callback",
            "omitted_drop",
        ):
            case = make_case()
            end = len(case[0])
            if cause == "retirement":
                tail = {"state": "session_transport", "active": False}
            elif cause == "omitted_drop":
                tail = deepcopy(next(e for e in case[0] if subject._pid(e) == 0x21))
                tail.update(state="notification_dropped", hostMonotonicNs=290)
            else:
                tail = command(
                    0x01, (), case[4], 290 if cause == "observed_callback" else None, 10
                )
            case[0].append(tail)
            with self.subTest(cause=cause):
                self.assertEqual(self.grade(case, end=end)["result"], "INCOMPLETE")
        case = make_case()
        end = len(case[0])
        case[0].extend(
            [
                {"state": "stopping", "sessionTransportActive": True},
                {"state": "session_transport", "active": False},
                {"state": "stopped"},
            ]
        )
        self.assertEqual(self.grade(case, end=end)["result"], "PASS")
        case[0][-2] = {"state": "detector_command"}
        self.assertEqual(self.grade(case, end=end)["result"], "INCOMPLETE")

    def test_later_wrong_capacity_and_reversed_or_duplicate_definition_order_refuse(
        self,
    ):
        for cause in ("capacity", "reversed", "duplicate"):
            case = make_case()
            if cause == "capacity":
                case[0].append(command(0x19, (), case[4], 285, 10))
                row = response(0x20, [1], 290, 15)
                case[0].extend([row, accepted_reply(row, 291)])
            else:
                requests = [
                    e
                    for e in case[0]
                    if subject._pid(e) == 0x17
                    and e["hostMonotonicNs"] > 240
                    and e["state"] == "notification_requested"
                ]
                if cause == "duplicate":
                    replace_reply(case[0], 0x17, [0x84, 0, 0, 0, 0])
                else:
                    for i, e in enumerate(requests):
                        value = case[4]["sweepDefinitions"][5 - i]
                        new = response(
                            0x17,
                            [0x80 | value["index"], *payload(value)[1:]],
                            e["hostMonotonicNs"],
                            e["globalTxSequence"],
                        )
                        at = case[0].index(e)
                        case[0][at] = new
                        case[0][at + 1] = accepted_reply(
                            new, new["hostMonotonicNs"] + 1
                        )
            with self.subTest(cause=cause):
                self.assertNotEqual(self.grade(case)["result"], "PASS")

    def test_independent_baseline_requires_fresh_capacity_and_all_six_slots(self):
        case = make_case()
        baseline = subject.find_sweep_baseline(case[0], MODEL, before_ns=160)
        self.assertEqual(baseline["baseline_event_index"], 1)
        self.assertEqual(len(baseline["definition_readbacks"]), 6)
        for cause in ("max", "slot", "stale_boundary"):
            case = make_case()
            if cause == "max":
                case[0][:] = [e for e in case[0] if subject._pid(e) != 0x20]
            elif cause == "slot":
                case[0][:] = [
                    e
                    for e in case[0]
                    if not (
                        subject._pid(e) == 0x17
                        and e["hostMonotonicNs"] < 160
                        and bytes.fromhex(e["payloadHex"])[5] & 0x3F == 5
                    )
                ]
            with self.subTest(cause=cause), self.assertRaises(subject.Incomplete):
                subject.find_sweep_baseline(
                    case[0],
                    MODEL,
                    before_ns=160,
                    after_event_index=5 if cause == "stale_boundary" else 0,
                )


if __name__ == "__main__":
    unittest.main()
