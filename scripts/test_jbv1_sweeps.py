"""Sweep protocol and generated-cache preservation using synthetic sources."""
import base64
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
from android import AndroidControlError, ActionResult, UiSnapshot, parse_ui
from behavior_state import Incomplete, atomic_json
import jbv1_sweeps as subject
from jbv1 import SUPPORTED_VERSION
from test_jbv1_controls import command
from test_jbv1_programming_contract import MODEL, accepted_reply, queued_reply
from test_jbv1_settings import node
from test_jbv1_sweep_contract import fixture, native, response


ORIGINAL_ROWS = [{"name": "Fixture A.G2", "updated": "2026-01-01 01:02:03", "pushed": ""},
                 {"name": "Fixture B.G2", "updated": "2026-01-02 01:02:03", "pushed": ""}]
CREATED_ROW = {"name": subject.OWNED_NAME, "updated": "2026-01-03 01:02:03", "pushed": ""}
RANGES = deepcopy(MODEL["sweepDefinitions"]) + [{"index": i, "lowerMHz": 0, "upperMHz": 0} for i in range(2, 6)]


def snapshot(raw, activity, when=10):
    return SimpleNamespace(raw_xml=raw, nodes=parse_ui(raw), foreground_activity=subject.PACKAGE + "/." + activity,
        host_start_ns=when, host_end_ns=when + 5, boot_id="fixture-boot", observation_backend="observer",
        observer_apk_sha256="b" * 64)


def catalog(rows=ORIGINAL_ROWS, *, when=10, hidden=False):
    def row(values, header=False):
        cells = "".join(node(subject.PACKAGE + ":id/" + resource, values[key]) for resource, key in
                        (("tvName", "name"), ("tvUpdated", "updated"), ("tvPushed", "pushed")))
        return node(children=cells, **{"class": "android.widget.TableRow", "clickable": str(not header).lower(),
            "long-clickable": str(not header).lower(), "visible-to-user": str(not hidden).lower()})
    body = row({"name": "Name", "updated": "Updated", "pushed": "Pushed"}, True) + "".join(row(item) for item in rows)
    return snapshot("<hierarchy>" + node(subject.PACKAGE + ":id/v1SweepsListTable", children=body) + "</hierarchy>",
                    "CustomSweepsListActivity", when)


def editor(ranges=RANGES, name="Unknown", when=20):
    body = node(subject.PACKAGE + ":id/etName", name)
    for i, item in enumerate(ranges, 1):
        def ghz(value):
            return "0" if value == 0 else f"{value // 1000}.{value % 1000:03d}"
        body += node(subject.PACKAGE + ":id/etLower" + str(i), ghz(item["lowerMHz"]))
        body += node(subject.PACKAGE + ":id/etUpper" + str(i), ghz(item["upperMHz"]))
    return snapshot("<hierarchy>" + body + "</hierarchy>", "CustomSweepsActivity", when)


def main(when=160):
    body = "".join(node(subject.PACKAGE + ":id/" + key, text) for key, text in (
        ("tvJBV1info", SUPPORTED_VERSION + " fixture"), ("tvV1C", "GN2"), ("tvProfileSweeps", "Unknown"), ("tvStatus", "L")))
    return snapshot("<hierarchy>" + body + "</hierarchy>", "V1Screen", when)


def confirmation(name=subject.OWNED_NAME, cancel="CANCEL", when=30):
    body = node(subject.PACKAGE + ":id/tvPrompt", "Delete " + name + "?")
    body += node(subject.PACKAGE + ":id/btOK", "OK", clickable="true")
    body += node(subject.PACKAGE + ":id/btCancel", cancel, clickable="true")
    return snapshot("<hierarchy>" + body + "</hierarchy>", "CustomSweepsListActivity", when)


def record(sample, source):
    sample.nodes = parse_ui(sample.raw_xml)
    raw = sample.raw_xml.encode()
    return {"session_id": "fixture-session", "boot_id": sample.boot_id, "package": subject.PACKAGE,
        "foreground_activity": sample.foreground_activity, "source_id": source,
        "host_bounds_ns": [sample.host_start_ns, sample.host_end_ns], "observation_backend": "observer",
        "observer_apk_sha256": "b" * 64, "ui_xml_sha256": hashlib.sha256(raw).hexdigest(),
        "fields": subject.read_fields(sample), "field_errors": {}}


class SweepParserTests(unittest.TestCase):
    def test_complete_catalog_editor_and_integer_mhz_dialog_are_independently_read(self):
        self.assertEqual(subject.read_catalog(catalog()), ORIGINAL_ROWS)
        self.assertEqual(subject.read_editor(editor()), {"name": "Unknown", "ranges": RANGES})
        body = node(subject.PACKAGE + ":id/tvMessageTitle", "Current Sweeps") + node(subject.PACKAGE + ":id/tvMessage", "1:  24050 - 24150\n2:  34100 - 34200")
        value = subject.read_current_sweeps(snapshot("<hierarchy>" + body + "</hierarchy>", "V1Screen"))
        self.assertEqual(value, MODEL["sweepDefinitions"])
        self.assertEqual(subject.read_delete_confirmation(confirmation())["name"], subject.OWNED_NAME)

    def test_partial_hidden_duplicate_and_malformed_catalogs_never_authorize_a_baseline(self):
        cases = [catalog(hidden=True), catalog(ORIGINAL_ROWS + [ORIGINAL_ROWS[0]]),
                 catalog([{**ORIGINAL_ROWS[0], "updated": "unknown"}, ORIGINAL_ROWS[1]])]
        source = catalog()
        source.raw_xml = source.raw_xml.replace("tvUpdated", "missing", 1)
        cases.append(source)
        for case in cases:
            with self.assertRaises(Incomplete):
                subject.read_catalog(case)
        with self.assertRaises(Incomplete):
            subject._catalog_baseline(ORIGINAL_ROWS + [CREATED_ROW])

    def test_complete_six_editor_slots_and_exact_positive_delete_controls_are_required(self):
        for sample in (editor(RANGES[:-1]), editor(name=""), editor([{**RANGES[0], "lowerMHz": 99999}] + RANGES[1:])):
            with self.assertRaises(Incomplete):
                subject.read_editor(sample)
        with self.assertRaises(Incomplete):
            subject.read_delete_confirmation(confirmation(cancel="Cancel"))
        partial = confirmation()
        partial.raw_xml = partial.raw_xml.replace("btOK", "other")
        with self.assertRaises(Incomplete):
            subject.read_delete_confirmation(partial)

    def test_editor_converts_exact_ghz_decimals_without_float_or_integer_mhz_aliases(self):
        original = editor()
        self.assertEqual(subject.read_editor(original)["ranges"], RANGES)
        for text in ("24050", "24.05", "24.0500", "024.050", "66.000", "0.000", "24,050", "NaN"):
            changed = editor()
            changed.raw_xml = changed.raw_xml.replace('text="24.050"', 'text="' + text + '"', 1)
            with self.subTest(text=text), self.assertRaises(Incomplete):
                subject.read_editor(changed)

    def test_old_reordered_decimal_or_partial_sweep_text_is_not_filled_from_the_fixture(self):
        for message in ("1:  24.050 - 24.150", "2:  24050 - 24150", "1:  disabled", "", "1:  24150 - 24050"):
            raw = "<hierarchy>" + node(subject.PACKAGE + ":id/tvMessageTitle", "Current Sweeps") + node(subject.PACKAGE + ":id/tvMessage", message) + "</hierarchy>"
            with self.assertRaises(Incomplete):
                subject.read_current_sweeps(snapshot(raw, "V1Screen"))

    def test_current_sweeps_requires_exact_visible_custom_title_and_body_ids(self):
        title = node(subject.PACKAGE + ":id/tvMessageTitle", "Current Sweeps")
        message = node(subject.PACKAGE + ":id/tvMessage", "1:  24050 - 24150\n2:  34100 - 34200")
        for defect in ("android_title", "android_message", "wrong_title", "wrong_message", "hidden_title", "hidden_message",
                       "duplicate_title", "duplicate_message", "wrong_text", "foreign_package"):
            changed_title, changed_message = title, message
            if defect in ("android_title", "wrong_title"):
                changed_title = title.replace(subject.PACKAGE + ":id/tvMessageTitle",
                    "android:id/alertTitle" if defect == "android_title" else subject.PACKAGE + ":id/otherTitle")
            elif defect in ("android_message", "wrong_message"):
                changed_message = message.replace(subject.PACKAGE + ":id/tvMessage",
                    "android:id/message" if defect == "android_message" else subject.PACKAGE + ":id/otherMessage")
            elif defect == "hidden_title":
                changed_title = title.replace('visible-to-user="true"', 'visible-to-user="false"')
            elif defect == "hidden_message":
                changed_message = message.replace('visible-to-user="true"', 'visible-to-user="false"')
            elif defect == "duplicate_title":
                changed_title += title
            elif defect == "duplicate_message":
                changed_message += message
            elif defect == "wrong_text":
                changed_title = title.replace("Current Sweeps", "Other Sweeps")
            else:
                changed_message = message.replace('package="' + subject.PACKAGE + '"', 'package="foreign.fixture"')
            raw = "<hierarchy>" + changed_title + changed_message + "</hierarchy>"
            with self.subTest(defect=defect), self.assertRaises(Incomplete):
                subject.read_current_sweeps(snapshot(raw, "V1Screen"))

    def test_cache_claim_binds_full_body_name_timestamp_and_every_unrelated_row(self):
        rows = deepcopy(ORIGINAL_ROWS) + [deepcopy(CREATED_ROW)]
        body = subject.read_editor(editor())
        claim = subject._owned_cache(ORIGINAL_ROWS, rows, body, MODEL["sweepDefinitions"])
        self.assertEqual(claim["row"], CREATED_ROW)
        for defect in ("duplicate", "unrelated", "timestamp", "body", "typed_zero", "name"):
            changed_rows, changed_body = deepcopy(rows), deepcopy(body)
            if defect == "duplicate":
                changed_rows.append(deepcopy(CREATED_ROW))
            elif defect == "unrelated":
                changed_rows[0]["updated"] = "2026-01-04 01:02:03"
            elif defect == "timestamp":
                changed_rows[-1]["updated"] = "2026-01-04 01:02:03"
            elif defect == "body":
                changed_body["ranges"][1]["upperMHz"] += 1
            elif defect == "name":
                changed_body["name"] = "Unrelated"
            else:
                changed_body["ranges"][2]["lowerMHz"] = False
            with self.subTest(defect=defect), self.assertRaises(Incomplete):
                subject._owned_cache(ORIGINAL_ROWS, changed_rows, changed_body, MODEL["sweepDefinitions"], previous=claim)
        with self.assertRaises(Incomplete):
            subject._owned_cache(ORIGINAL_ROWS, rows, {**body, "name": "Unrelated"}, MODEL["sweepDefinitions"])


class Clock:
    def __init__(self):
        self.value = 200

    def __call__(self):
        self.value += 20
        return self.value


class SweepRig:
    def __init__(self, directory):
        self.directory, self.clock = Path(directory), Clock()
        self.events = deepcopy(fixture()[0][:4])
        self.model, self.sequence, self.tx = deepcopy(MODEL), 1, 1
        self.catalog_rows = deepcopy(ORIGINAL_ROWS)
        self.editor_body = subject.read_editor(editor())
        self.inputs, self.deletes, self.long_clicks = [], 0, 0
        self.lost_on, self.lost_off, self.no_input = False, False, False
        self.delete_lost, self.delete_applies, self.long_accepted = False, True, True
        self.changed_prompt = None
        self.pump = lambda: None
        self.wait = lambda seconds: setattr(self.clock, "value", self.clock.value + 15_000_000_000)
        self.replay = SimpleNamespace(events=self.events, health_problem=lambda: "")
        self.driver = SimpleNamespace(session_id="fixture-session", boot_id="fixture-boot", observations=[], actions=[], observation_errors=[])
        self.driver.directory = self.directory / "android"
        self.driver.directory.mkdir()
        self.driver.semantic_click, self.driver.semantic_long_click = self.click, self.long_click
        self.proof = {"identity": {"git": "fixture", "image": "fixture"}, "upstream_anchor_index": 1}
        self.path = self.directory / "proof.json"
        self.navigation = SimpleNamespace(driver=self.driver, proof=self.proof, save=self.save, open_quick=self.open_quick,
            show_current=self.show_current, reconnect=self.reconnect, catalog=self.catalog, editor=self.editor,
            cold_main=lambda label: None, wait=self.nav_wait)
        first = self.observe(catalog(when=10), "original-catalog")
        before = self.observe(main(), "original-main")
        wire = subject.find_user_bytes_baseline(self.events, self.model, before_ns=160)
        self.initial, self.original_catalog = {"model": deepcopy(self.model), "witness": before, "wire": wire}, first

    def observe(self, sample, source):
        row = record(sample, source)
        path = self.driver.directory / (source + ".xml")
        path.write_text(sample.raw_xml)
        row["ui_xml_path"] = path.name
        self.driver.observations.append(row)
        return row

    def save(self):
        atomic_json(self.path, self.proof)

    def open_quick(self, before, *, deadline_ns):
        sample = main(self.clock())
        sample.raw_xml = "<hierarchy>" + "".join(node(subject.PACKAGE + ":id/" + resource, text,
            clickable="true", **{"class": "android.widget.TextView"})
            for resource, text in (("tvCF", "CF"), ("tvClose", "CLOSE"), ("tvX", "X"))) + "</hierarchy>"
        return self.observe(sample, "popup-" + str(len(self.driver.observations)))

    def click(self, label, selector, *, value=None, context=()):
        if selector.resource_id.endswith("/btOK"):
            saved = json.loads((self.directory / subject.RECOVERY_FILE).read_text())
            assert saved["delete_confirmation"]["status"] == "intent_recorded"
            assert len(context) == 3 and context[0].text == "Delete " + subject.OWNED_NAME + "?"
            if self.changed_prompt is not None:
                raise Incomplete("native context changed before input")
            self.deletes += 1
            if self.delete_applies:
                self.catalog_rows = deepcopy(ORIGINAL_ROWS)
            action = {"host_bounds_ns": [self.clock(), self.clock()], "input_method": "semantic_click"}
            self.driver.actions.append(action)
            if self.delete_lost:
                raise Incomplete("confirmation receipt lost")
            return action
        saved = json.loads((self.directory / subject.RECOVERY_FILE).read_text())
        assert saved["intents"][-1]["status"] == "intent_recorded"
        if self.no_input:
            raise Incomplete("CF control unavailable before input")
        source = self.driver.observations[-1]
        action = native(source, value, self.clock())
        payload = json.loads(base64.b64decode(action["control_receipt"]["request_target_base64"]))
        payload["selector"] = {key: val for key, val in vars(selector).items() if val is not None}
        action["control_receipt"]["request_target_base64"] = base64.b64encode(json.dumps(payload).encode()).decode()
        self.model["userBytes"] = subject.cf_user_bytes_target(MODEL, enabled=value)
        self.sequence += 1
        when = action["host_bounds_ns"][0] + 2
        self.events.append(command(0x13, self.model["userBytes"], self.model, when, self.sequence))
        self.inputs.append(value)
        self.driver.actions.append(action)
        if value:
            for event in deepcopy(fixture()[0][5:]):
                if "hostMonotonicNs" in event:
                    event["hostMonotonicNs"] += when - 205
                if "attemptedHostMonotonicNs" in event:
                    event["attemptedHostMonotonicNs"] += when - 205
                self.events.append(event)
            self.sequence, self.tx = 5, 6
            self.catalog_rows = deepcopy(ORIGINAL_ROWS) + [deepcopy(CREATED_ROW)]
            self.clock.value = self.events[-1]["hostMonotonicNs"] + 20
        if (value and self.lost_on) or (not value and self.lost_off):
            receipt = action["control_receipt"]
            action["control_receipt"] = {key: receipt[key] for key in (
                "control_action", "observer_apk_sha256", "request_target_base64")}
            action["control_receipt"].update(response_admitted=False, input_method="semantic_click", target_steps=0,
                                           target_role="anchor", request="fixture-request")
            action.update(outcome="error", error_code="uncertain_dispatch")
            raise Incomplete("CF input receipt lost after actual effect")
        return action

    def show_current(self, *, deadline_ns):
        source = main(self.clock())
        source.raw_xml = "<hierarchy>" + node(subject.PACKAGE + ":id/tvMessageTitle", "Current Sweeps") + node(subject.PACKAGE + ":id/tvMessage", "1:  24050 - 24150\n2:  34100 - 34200") + "</hierarchy>"
        return self.observe(source, "current-" + str(len(self.driver.observations)))

    def reconnect(self, label, *, deadline_ns, expected_model=None):
        if expected_model is not None and not subject._same(self.model, expected_model):
            raise Incomplete("actual model differs from expected source scope")
        self.sequence += 1
        index = len(self.events)
        self.events.append(command(0x11, (), self.model, self.clock(), self.sequence))
        self.tx += 1
        reply = queued_reply(self.model["userBytes"], self.clock(), self.tx)
        self.events.extend([reply, accepted_reply(reply, self.clock())])
        row = self.observe(main(self.clock()), "reopened-" + str(len(self.driver.observations)))
        wire = subject.find_user_bytes_baseline(self.events, self.model, before_ns=row["host_bounds_ns"][0], after_event_index=index)
        return {"model": deepcopy(self.model), "witness": row, "wire": wire}

    def catalog(self, label, **kwargs):
        return self.observe(catalog(self.catalog_rows, when=self.clock()), "catalog-" + str(len(self.driver.observations)))

    def editor(self, before, label):
        row = self.observe(editor(self.editor_body["ranges"], self.editor_body["name"], self.clock()), "editor-" + str(len(self.driver.observations)))
        return row, self.catalog(label)

    def long_click(self, label, selector, **kwargs):
        self.long_clicks += 1
        source = self.catalog("native-source")
        action = {"input_method": "semantic_long_click", "source_id": source["source_id"],
            "host_bounds_ns": [self.clock(), self.clock()], "raw_source": {"sha256": source["ui_xml_sha256"]},
            "control_receipt": {"control_action": "long_click", "action_id": "32", "response_admitted": True,
                "action_attempted": True, "accepted": self.long_accepted, "anchor_resource_id": subject.PACKAGE + ":id/tvName",
                "anchor_text": subject.OWNED_NAME, "target_class": "android.widget.TableRow"}}
        self.driver.actions.append(action)
        if not self.long_accepted:
            raise Incomplete("native long click returned false")
        return action

    def nav_wait(self, expected, label, **kwargs):
        if expected["screen"] == "delete_sweep_confirmation":
            return self.observe(confirmation(when=self.clock()), "delete-dialog")
        return self.catalog(label)

    def owner(self):
        return subject._Owner(self, self.navigation, self.initial, self.original_catalog,
                              {"identity": self.proof["identity"], "boot_id": "fixture-boot"})


def evaluate(runner, driver, expected, **kwargs):
    return kwargs["judge"](deadline_ns=kwargs["deadline_ns"], observed_until_ns=runner.clock())


class SweepRuntimeTests(unittest.TestCase):
    def test_actual_cf_read_and_original_restore_use_frozen_packet_contract(self):
        with tempfile.TemporaryDirectory() as directory:
            rig = SweepRig(directory)
            with patch.object(subject.time, "monotonic_ns", rig.clock), patch.object(subject, "_wait_app", evaluate):
                owner = rig.owner()
                self.assertEqual(owner.read()["result"], "PASS")
                self.assertEqual(owner.capture_cache()["row"], CREATED_ROW)
                self.assertEqual(owner.restore_live()["result"], "PASS")
                self.assertEqual(rig.model, MODEL)
                self.assertEqual(rig.inputs, [True, False])
                with self.assertRaises(Incomplete):
                    owner.cleanup_cache()
                self.assertEqual(rig.deletes, 0)

    def test_lost_cf_receipts_are_not_retried_but_proven_original_state_allows_cache_recovery(self):
        for route in ("on", "off"):
            with self.subTest(route=route), tempfile.TemporaryDirectory() as directory:
                rig = SweepRig(directory)
                rig.lost_on = route == "on"
                with patch.object(subject.time, "monotonic_ns", rig.clock), patch.object(subject, "_wait_app", evaluate):
                    owner = rig.owner()
                    if route == "on":
                        with self.assertRaises(Incomplete):
                            owner.read()
                    else:
                        owner.read()
                        rig.lost_off = True
                    result = owner.restore_live()
                    self.assertEqual(result["result"], "INCOMPLETE")
                    self.assertEqual(owner.data["protocol_restoration"], "verified")
                self.assertEqual(rig.inputs, [True, False])
                self.assertEqual(rig.model, MODEL)

    def test_preinput_failure_preserves_original_and_requires_no_cf_off(self):
        with tempfile.TemporaryDirectory() as directory:
            rig = SweepRig(directory)
            rig.no_input = True
            with patch.object(subject.time, "monotonic_ns", rig.clock), patch.object(subject, "_wait_app", evaluate):
                owner = rig.owner()
                with self.assertRaises(Incomplete):
                    owner.read()
                self.assertEqual(owner.restore_live()["result"], "PASS")
            self.assertEqual(rig.inputs, [])

    def test_request_only_uncertainty_does_not_own_a_wrong_stale_or_unbound_write(self):
        for defect in ("selector", "target", "source", "session", "boot", "clock", "error", "path", "steps"):
            with self.subTest(defect=defect), tempfile.TemporaryDirectory() as directory:
                rig = SweepRig(directory)
                rig.lost_on = True
                with patch.object(subject.time, "monotonic_ns", rig.clock):
                    owner = rig.owner()
                    with self.assertRaises(Incomplete):
                        owner.read()
                    action = owner.data["intents"][0]["action"]
                    if defect in ("selector", "path", "steps"):
                        payload = json.loads(base64.b64decode(action["control_receipt"]["request_target_base64"]))
                        if defect == "selector":
                            payload["selector"]["text"] = "X"
                        elif defect == "path":
                            payload["path"] = "not a native path"
                        else:
                            payload["target_steps"] = False
                        action["control_receipt"]["request_target_base64"] = base64.b64encode(json.dumps(payload).encode()).decode()
                    elif defect == "target":
                        action["target"]["resource_id"] = subject.PACKAGE + ":id/tvX"
                    elif defect == "source":
                        action["raw_source"]["sha256"] = "0" * 64
                    elif defect == "clock":
                        action["host_bounds_ns"] = [1, 2]
                    elif defect == "error":
                        action["error_code"] = "unsupported_protocol"
                    else:
                        action[defect + "_id"] = "other"
                    with self.assertRaises(Incomplete):
                        owner.current()
                    self.assertEqual(rig.inputs, [True])
                    self.assertNotEqual(owner.data["protocol_restoration"], "verified")

    def test_constructor_and_history_refuse_existing_cache_invalid_fixture_or_unowned_changes(self):
        for defect in ("existing_cache", "sweeps", "region", "retired", "wrong_byte", "write15"):
            with self.subTest(defect=defect), tempfile.TemporaryDirectory() as directory:
                rig = SweepRig(directory)
                if defect == "existing_cache":
                    rig.original_catalog["fields"]["catalog"] = ORIGINAL_ROWS + [CREATED_ROW]
                elif defect == "sweeps":
                    rig.initial["model"]["sweepDefinitions"] = []
                elif defect == "region":
                    rig.initial["model"]["userBytes"][1] &= ~1
                with patch.object(subject.time, "monotonic_ns", rig.clock):
                    if defect in ("existing_cache", "sweeps", "region"):
                        with self.assertRaises(Incomplete):
                            rig.owner()
                    else:
                        owner = rig.owner()
                        if defect == "retired":
                            rig.events.append({"state": "session_transport", "active": False, "observerHostMonotonicNs": 10**12})
                        else:
                            altered = deepcopy(rig.model)
                            altered["userBytes"][0] ^= 1
                            rig.events.append(command(0x13 if defect == "wrong_byte" else 0x15, altered["userBytes"],
                                                      altered, rig.clock(), rig.sequence + 1))
                        with self.assertRaises(Incomplete):
                            owner.current()
                self.assertEqual(rig.inputs, [])


class CacheRecoveryTests(unittest.TestCase):
    def ready(self, directory):
        rig = SweepRig(directory)
        with patch.object(subject.time, "monotonic_ns", rig.clock), patch.object(subject, "_wait_app", evaluate):
            owner = rig.owner()
            owner.read()
            owner.capture_cache()
            owner.restore_live()
        owner.data["source_finished"] = {"graceful": True}
        rig.replay = None
        return rig, owner

    def test_only_owned_row_is_deleted_once_and_original_catalog_is_verified_after_cold_reopen(self):
        for accepted in (True, False):
            with self.subTest(accepted=accepted), tempfile.TemporaryDirectory() as directory:
                rig, owner = self.ready(directory)
                rig.long_accepted = accepted
                self.assertEqual(owner.cleanup_cache()["result"], "PASS")
                self.assertEqual(rig.catalog_rows, ORIGINAL_ROWS)
                self.assertEqual((rig.long_clicks, rig.deletes), (1, 1))
                self.assertEqual(owner.data["restoration"], "verified")

    def test_changed_catalog_timestamp_or_body_refuses_delete_before_any_navigation(self):
        for defect in ("timestamp", "other_row", "body", "duplicate"):
            with self.subTest(defect=defect), tempfile.TemporaryDirectory() as directory:
                rig, owner = self.ready(directory)
                if defect == "timestamp":
                    rig.catalog_rows[-1]["updated"] = "2026-01-04 01:02:03"
                elif defect == "other_row":
                    rig.catalog_rows[0]["pushed"] = "Changed"
                elif defect == "body":
                    rig.editor_body["ranges"][0]["upperMHz"] += 1
                else:
                    rig.catalog_rows.append(deepcopy(CREATED_ROW))
                with self.assertRaises(Incomplete):
                    owner.cleanup_cache()
                self.assertEqual((rig.long_clicks, rig.deletes), (0, 0))

    def test_native_prompt_context_change_blocks_confirmation_and_does_not_repeat_it(self):
        with tempfile.TemporaryDirectory() as directory:
            rig, owner = self.ready(directory)
            rig.changed_prompt = "Delete Unrelated.G2?"
            with self.assertRaises(Incomplete):
                owner.cleanup_cache()
            self.assertEqual(rig.deletes, 0)
            with self.assertRaises(Incomplete):
                owner.cleanup_cache()
            self.assertEqual((rig.long_clicks, rig.deletes), (1, 0))

    def test_uncertain_confirmation_is_resolved_only_by_catalog_state_and_never_repeated(self):
        for applies in (True, False):
            with self.subTest(applies=applies), tempfile.TemporaryDirectory() as directory:
                rig, owner = self.ready(directory)
                rig.delete_lost, rig.delete_applies = True, applies
                if applies:
                    self.assertEqual(owner.cleanup_cache()["result"], "PASS")
                else:
                    with self.assertRaises(Incomplete):
                        owner.cleanup_cache()
                    with self.assertRaises(Incomplete):
                        owner.cleanup_cache()
                self.assertEqual((rig.long_clicks, rig.deletes), (1, 1))


class NavigationDevice:
    def __init__(self, fault=None):
        self.observation_backend="observer"
        self.observer_apk_sha256='b'*64
        self.timeout_s=.0001
        self.fault=fault
        self.counter=self.calls=self.gestures=0
        self.now=1000
        self.dialog=False
    def snapshot(self, *, deadline_ns=None):
        self.counter+=1
        raw=main().raw_xml.replace('</hierarchy>',node(subject.PACKAGE+':id/llSettings',
            **{'class':'android.widget.LinearLayout'})+'</hierarchy>')
        if self.dialog:
            raw='<hierarchy>'+node(subject.PACKAGE + ':id/tvMessageTitle','Current Sweeps')+node(subject.PACKAGE + ':id/tvMessage',
                '1:  24050 - 24150\n2:  34100 - 34200')+'</hierarchy>'
        if self.counter==3 and self.fault=='context':raw=raw.replace('Unknown','Different')
        if self.counter==3 and self.fault=='version':raw=raw.replace(subject.SUPPORTED_VERSION,'2099.01.01')
        if self.counter==3 and self.fault=='generation':raw=raw.replace('GN2','GN1')
        start=1000+self.counter*100
        if self.counter==3 and self.fault=='expired':start=10_000_001
        return UiSnapshot(parse_ui(raw),raw,start,start+10,1.,1.1,subject.PACKAGE+'/.V1Screen',
            'other' if self.counter==3 and self.fault=='boot' else 'fixture-boot',observation_backend='observer',
            observer_apk_sha256='b'*64,observer_protocol='1',observer_version=subject.OBSERVER_VERSION)
    def validated_area_double_tap(self, selector, *, context, deadline_ns=None):
        assert deadline_ns == 10_000_000
        self.calls+=1
        source=self.snapshot()
        target=source.select_unique(selector)
        start,end=source.host_end_ns+10,source.host_end_ns+20
        def describe(item):
            return {key:item.attributes.get(key,'') for key in ('package','resource-id','text','content-desc','class','bounds')}
        payload={'path':[describe(target)],'selector':{key:value for key,value in vars(selector).items() if value is not None},
            'target_steps':0,'context':[{'selector':{key:value for key,value in vars(item).items() if value is not None},
                'description':describe(source.select_unique(item)),'checkable':source.select_unique(item).checkable,
                'checked':source.select_unique(item).checked} for item in context]}
        receipt={'request':str(self.calls)*32,'response_admitted':True,'control_error':'target_changed',
            'action_attempted':'false','accepted':'unknown','control_action':'validated_area_double_tap',
            'input_method':'validated_area_double_tap','control_protocol':'4','control_version':subject.OBSERVER_VERSION,
            'action_id':'0','target_role':'noninteractive_area','context_validated':'false','context_count':'3',
            'tap_count_requested':'2','before_ns':'0','action_start_ns':'0','action_end_ns':'0',
            'observer_apk_sha256':'b'*64,'request_target_base64':base64.b64encode(json.dumps(payload).encode()).decode()}
        for event in ('tap1_down','tap1_up','tap2_down','tap2_up'):
            receipt.update({event+'_attempts':'0',event+'_accepted':'unknown',
                **{event+suffix:'0' for suffix in ('_start_ns','_end_ns','_uptime_ms')}})
        if self.calls==1:
            mutations={'attempted':('action_attempted','true'),'unknown':('action_attempted','unknown'),
                'touch':('tap1_down_attempts','1'),'unadmitted':('response_admitted',False),
                'other_error':('control_error','foreground_window_changed'),'protocol':('control_protocol','3'),
                'helper':('observer_apk_sha256','a'*64),'nonce':('request','bad')}
            if self.fault in mutations:
                key,value=mutations[self.fault];receipt[key]=value
            if self.fault in ('changed_target_count', 'dialog_already_visible'):
                receipt['control_error'] = 'target_not_unique'
                self.dialog = self.fault == 'dialog_already_visible'
            if self.fault=='missing':del receipt['tap2_up_attempts']
            if self.fault=='payload':
                payload['context'][0]['selector']['text']='wrong';receipt['request_target_base64']=base64.b64encode(json.dumps(payload).encode()).decode()
            if self.fault=='budget_after_error':self.now=10_000_001
            raise AndroidControlError('controller_rejected_or_uncertain',receipt,host_start_ns=start,host_end_ns=end,
                snapshot=source,node=target,raw_control_response='fixture admitted zero-touch response')
        if self.fault=='repeated':
            raise AndroidControlError('controller_rejected_or_uncertain',receipt,host_start_ns=start,host_end_ns=end,
                snapshot=source,node=target,raw_control_response='fixture second zero-touch response')
        self.gestures+=1
        if self.fault=='uncertain_second':
            raise AndroidControlError('uncertain_dispatch',{'response_admitted':False},host_start_ns=start,
                host_end_ns=end,snapshot=source,node=target,raw_control_response=None)
        self.dialog=True
        return ActionResult(start,end,source,target,input_method='validated_area_double_tap',
            control_receipt={'response_admitted':True,'action_attempted':True,'accepted':True})


class SweepNavigationRefreshTests(unittest.TestCase):
    def setup_navigation(self,directory,fault=None):
        device=NavigationDevice(fault)
        driver=subject.Jbv1Driver(device,Path(directory)/'android',session_id='fixture-navigation',
            package=subject.PACKAGE,read_fields=subject.read_fields)
        proof={'app_lifecycle':[]}
        runner=SimpleNamespace(pump=lambda:None,replay=None,wait=lambda duration:None)
        navigation=subject._Navigation(runner,driver,proof,Path(directory)/'proof.json')
        if fault=='save_expired':
            original_save=navigation.save
            def save():
                original_save()
                if len(proof.get('current_sweeps_navigation',{}).get('controller_attempts',[]))==2:
                    device.now=10_000_001
            navigation.save=save
        return navigation,device,driver,proof

    def test_authenticated_zero_touch_refresh_retains_error_and_source_before_one_actual_gesture(self):
        with tempfile.TemporaryDirectory() as directory:
            nav,device,driver,proof=self.setup_navigation(directory)
            with patch.object(subject.time,'monotonic_ns',lambda:device.now):
                result=nav.show_current(deadline_ns=10_000_000)
            self.assertEqual(result['fields']['screen'],'current_sweeps')
            self.assertEqual((device.calls,device.gestures),(2,1))
            self.assertTrue(proof['current_sweeps_navigation']['refresh_used'])
            self.assertEqual(proof['current_sweeps_navigation']['original_deadline_ns'],10_000_000)
            first=driver.actions[0]
            for field in ('raw_source','raw_control_response'):
                self.assertTrue((driver.directory/first[field]['path']).is_file())
            self.assertEqual(first['control_receipt']['action_attempted'],'false')
            self.assertEqual(len(driver.actions),2)
            with self.assertRaises(Incomplete):
                # A later call with Main must not create another gesture budget.
                device.dialog=False
                nav.show_current(deadline_ns=10_000_000)
            self.assertEqual(device.gestures,1)

    def test_changed_target_count_requires_fresh_ui_before_one_gesture(self):
        for fault, gestures in (("changed_target_count", 1), ("dialog_already_visible", 0)):
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as directory:
                nav, device, driver, proof = self.setup_navigation(directory, fault)
                with patch.object(subject.time, "monotonic_ns", lambda: device.now):
                    row = nav.show_current(deadline_ns=10_000_000)
                self.assertEqual(row["fields"]["screen"], "current_sweeps")
                self.assertEqual((device.calls, device.gestures), (1 + gestures, gestures))
                self.assertTrue(proof["current_sweeps_navigation"]["refresh_used"])
                self.assertEqual(driver.actions[0]["control_receipt"]["action_attempted"], "false")

    def test_unknown_attempted_unadmitted_wrong_context_or_expired_cases_do_not_redispatch(self):
        for fault in ('attempted','unknown','touch','missing','unadmitted','other_error','protocol','helper','nonce',
                      'payload','context','version','generation','boot','expired','budget_after_error','save_expired'):
            with self.subTest(fault=fault),tempfile.TemporaryDirectory() as directory:
                nav,device,driver,proof=self.setup_navigation(directory,fault)
                with patch.object(subject.time,'monotonic_ns',lambda:device.now),self.assertRaises((Incomplete,AndroidControlError)):
                    nav.show_current(deadline_ns=10_000_000)
                self.assertEqual(device.calls,1)
                self.assertEqual(device.gestures,0)
                self.assertEqual(len(driver.actions),1)

    def test_second_rejection_or_uncertain_input_is_never_followed_by_a_third_controller(self):
        for fault in ('repeated','uncertain_second'):
            with self.subTest(fault=fault),tempfile.TemporaryDirectory() as directory:
                nav,device,driver,proof=self.setup_navigation(directory,fault)
                with patch.object(subject.time,'monotonic_ns',lambda:device.now),self.assertRaises(AndroidControlError):
                    nav.show_current(deadline_ns=10_000_000)
                self.assertEqual(device.calls,2)
                self.assertLessEqual(device.gestures,1)
                self.assertEqual(len(driver.actions),2)

    def test_expired_original_deadline_prevents_any_controller_start(self):
        with tempfile.TemporaryDirectory() as directory:
            nav,device,driver,proof=self.setup_navigation(directory)
            device.now=10_000_001
            with patch.object(subject.time,'monotonic_ns',lambda:device.now),self.assertRaises(Incomplete):
                nav.show_current(deadline_ns=10_000_000)
            self.assertEqual((device.calls,device.gestures),(0,0))


class AlternateChooserTests(unittest.TestCase):
    def chooser(self):
        def button(resource, text, enabled=True):
            return node(subject.PACKAGE + ":id/" + resource, text, **{
                "class": "android.widget.Button", "clickable": "true", "enabled": str(enabled).lower(),
                "actions": "4,16" if enabled else "4"})
        return snapshot("<hierarchy>" + "".join((button("btCancel","CANCEL"), button("btOK","PUSH",False),
                        button("btProfiles","PROFILES"), button("btSweeps","SWEEPS"))) + "</hierarchy>", "V1Screen")

    def test_chooser_requires_all_distinct_controls_on_supported_screen(self):
        ui = self.chooser()
        self.assertEqual(subject.read_fields(ui), {"screen":"sweep_push_chooser"})
        for bad in (ui.raw_xml.replace('text="PUSH"', 'text="OK"'), ui.raw_xml.replace('id/btSweeps','id/other'),
                    ui.raw_xml.replace("CANCEL", "DELETE"), ui.raw_xml.replace('enabled="false"', 'enabled="true"'),
                    ui.raw_xml.replace("</hierarchy>", ui.raw_xml.split("<hierarchy>")[1])):
            self.assertFalse(subject.is_push_chooser(snapshot(bad,"V1Screen")))
        self.assertFalse(subject.is_push_chooser(snapshot(ui.raw_xml,"MainActivity")))

    def test_read_recovery_uses_remaining_deadline_with_recorded_operation_durations(self):
        # Anchor time zero at the original slow input return. A read-only semantic
        # click and app observation model the CANCEL and Main that were never run.
        anchor = 100_000_000_000
        deadline = anchor + 19_567_007_333
        now = anchor
        read_starts = []
        actions = []
        fields = {"screen": "v1", "connected": True, "device_generation": "GN2",
                  "app_info": "version", "programming_profile_label": "Unknown"}
        main_row = {"source_id": "main", "fields": fields}

        def read(label, selector, *, context, deadline_ns):
            nonlocal now
            self.assertEqual(deadline_ns, deadline)
            read_starts.append(now)
            if len(read_starts) == 1:
                actions.append({"host_bounds_ns": [anchor - 1_621_000_000, anchor],
                                "source_id": "ui-before", "raw_source": {"path": "source.xml"},
                                "raw_control_response": {"path": "response.txt"}})
                raise AndroidControlError("dispatched_double_tap_dwell_exceeded", {
                    "response_admitted": True, "action_attempted": True, "accepted": True})
            start = now
            now += 2_939_989_042
            action = {"host_bounds_ns": [start, now]}
            actions.append(action)
            return action

        def observe_dialog(*, start_ns, deadline_ns):
            nonlocal now
            self.assertEqual((start_ns, deadline_ns), (now, deadline))
            if len(read_starts) == 1:
                now += 1_950_558_208
                return {"source_id": "chooser", "fields": {"screen": "sweep_push_chooser"}}
            now += 1_972_204_042
            return {"source_id": "table", "fields": {"screen": "current_sweeps"}}

        def cancel(label, selector, *, context, snapshot_ready, deadline_ns):
            nonlocal now
            self.assertEqual((selector.text, deadline_ns), ("CANCEL", deadline))
            start = now
            now += 2_602_668_833
            action = {"host_bounds_ns": [start, now]}
            actions.append(action)
            return action

        def wait_main(expected, label, *, start_ns, deadline_ns):
            nonlocal now
            self.assertEqual((expected, start_ns, deadline_ns), (fields, now, deadline))
            now += 1_904_794_875
            return main_row

        nav = object.__new__(subject._Navigation)
        nav.driver = SimpleNamespace(actions=actions, observe=lambda *args, **kwargs: main_row,
                                     validated_area_double_tap=read, semantic_click=cancel)
        nav.runner = SimpleNamespace(replay=SimpleNamespace(events=[
            {"hostMonotonicNs": 1, "state": "detector_command", "modelState": deepcopy(MODEL)}]))
        nav.device = SimpleNamespace(timeout_s=15)
        nav.proof = {}
        nav.save = lambda: None
        nav.wait = wait_main
        nav.wait_read_dialog = observe_dialog
        with patch.object(subject.time, "monotonic_ns", lambda: now):
            self.assertEqual(nav.show_current(deadline_ns=deadline)["source_id"], "table")
        self.assertEqual(len(read_starts), 2)
        self.assertEqual(deadline - read_starts[-1], 13_108_985_417)
        self.assertEqual(deadline - now, 8_196_792_333)

    def test_only_cancel_and_one_read_are_possible_and_remain_bound_to_model(self):
        chooser = self.chooser()
        scenarios = {
            "overlong_then_table": ["read", "CANCEL", "read"],
            "short_then_table": ["read", "CANCEL", "read"],
            "second_chooser": ["read", "CANCEL", "read"],
            "other_dialog": ["read"],
            "overlong_then_immediate_table": ["read"],
            "unadmitted_input": ["read"],
            "missing_raw_response": ["read"],
            "unverified_source": ["read"],
            "model_changed": ["read", "CANCEL"],
            "cancel_ambiguous": ["read", "CANCEL"],
        }
        for scenario, expected_calls in scenarios.items():
            with self.subTest(scenario=scenario):
                calls, actions = [], []
                fields = {"screen": "v1", "connected": True, "device_generation": "GN2",
                          "app_info": "version", "programming_profile_label": "Unknown"}
                baseline = {"source_id": "main", "fields": fields}
                replay = [{"hostMonotonicNs": 1, "state": "detector_command", "modelState": deepcopy(MODEL)}]

                def read(*args, **kwargs):
                    calls.append("read")
                    action = {"host_bounds_ns": [10, 20], "source_id": "ui-before",
                              "raw_source": {"path": "source.xml"}, "raw_control_response": {"path": "response.txt"}}
                    if scenario == "missing_raw_response":
                        del action["raw_control_response"]
                    if scenario == "unverified_source":
                        action["source_capture_error"] = "Incomplete"
                    actions.append(action)
                    if len(calls) == 1 and scenario != "short_then_table":
                        raise AndroidControlError("dispatched_double_tap_dwell_exceeded", {
                            "response_admitted": scenario != "unadmitted_input",
                            "action_attempted": True, "accepted": True})
                    return action

                def cancel(label, target, *, context, snapshot_ready, deadline_ns):
                    self.assertEqual(target.text, "CANCEL")
                    self.assertEqual([item.text for item in context], ["PROFILES", "SWEEPS"])
                    self.assertTrue(snapshot_ready(chooser))
                    calls.append(target.text)
                    if scenario == "cancel_ambiguous":
                        raise AndroidControlError("ambiguous_cancel", {"action_attempted": True})
                    action = {"host_bounds_ns": [25, 30]}
                    actions.append(action)
                    return action

                def read_dialog(*, start_ns, deadline_ns):
                    self.assertEqual(deadline_ns, 1000)
                    if scenario == "other_dialog":
                        raise Incomplete("no supported dialog observed")
                    if scenario == "overlong_then_immediate_table" or (len(calls) > 1 and scenario != "second_chooser"):
                        return {"fields": {"screen": "current_sweeps"}}
                    return {"source_id": "chooser", "fields": subject.read_fields(chooser)}

                def wait(expected, label, **kwargs):
                    self.assertEqual(expected, fields)
                    self.assertEqual(kwargs["deadline_ns"], 1000)
                    if scenario == "model_changed":
                        changed = deepcopy(MODEL)
                        changed["userBytes"][0] ^= 1
                        replay.append({"hostMonotonicNs": 29, "state": "detector_command", "modelState": changed})
                    return baseline

                nav = object.__new__(subject._Navigation)
                nav.driver = SimpleNamespace(actions=actions, observe=lambda *args, **kwargs: baseline,
                    validated_area_double_tap=read, semantic_click=cancel)
                nav.runner = SimpleNamespace(replay=SimpleNamespace(events=replay))
                nav.device = SimpleNamespace(timeout_s=0)
                nav.proof = {}
                nav.save = lambda: None
                nav.wait = wait
                nav.wait_read_dialog = read_dialog
                with patch.object(subject.time, "monotonic_ns", lambda: 1):
                    if scenario in {"overlong_then_table", "short_then_table", "overlong_then_immediate_table"}:
                        self.assertEqual(nav.show_current(deadline_ns=1000)["fields"]["screen"], "current_sweeps")
                    else:
                        with self.assertRaises((Incomplete, AndroidControlError)):
                            nav.show_current(deadline_ns=1000)
                self.assertEqual(calls, expected_calls)


class SweepFinalSealTests(unittest.TestCase):
    def ready(self, directory, *, heartbeat=False):
        rig = SweepRig(directory)
        with patch.object(subject.time, "monotonic_ns", rig.clock), patch.object(subject, "_wait_app", evaluate):
            owner = rig.owner()
            owner.read()
            on = owner.data["intents"][0]
            if heartbeat:
                rig.tx += 1
                queued = response(0x31, [56,56,0,0,0,12,12,64], on["closed_ns"]-2, rig.tx)
                rig.events.extend([queued, accepted_reply(queued, on["closed_ns"]+1)])
            owner.restore_live()
        return rig, owner

    def finish(self, rig, *, extra=(), stop=None):
        events = deepcopy(rig.events) + list(extra)
        events += [stop if stop is not None else {"state":"stopping", "sessionTransportActive":True},
                   {"state":"session_transport", "active":False}, {"state":"stopped"}]
        path = rig.directory / "jbv1/replay/behavior_replay_result.json"
        path.parent.mkdir(parents=True, exist_ok=True)
        subject.atomic_json(path, {"returncode":0, "graceful_stop_confirmed":True, "events":events})
        rig.proof["replay_sha256"] = hashlib.sha256(path.read_bytes()).hexdigest()
        rig.replay = None
        return events, path

    def test_final_drain_retains_late_heartbeat_and_original_epoch_without_future_off_cohort(self):
        with tempfile.TemporaryDirectory() as directory:
            rig, owner = self.ready(directory, heartbeat=True)
            original = deepcopy(owner.data["intents"])
            owner.revalidate()  # Raw source validation does not seal a live prefix.
            with self.assertRaises(Incomplete):
                owner.seal_final()
            events, path = self.finish(rig)
            on = original[0]
            common = dict(original_model=owner.original, baseline_event_index=owner.data["baseline"]["wire"]["baseline_event_index"],
                input_target={k:v for k,v in vars(subject._cf_selector()).items() if v is not None},
                deadline_ns=on["response_deadline_ns"], observed_until_ns=on["closed_ns"])
            omitted = subject.grade_cf_sweep_read(events, owner.data["baseline"]["witness"], on["action"],
                rig.driver.observations, event_end_index=on["event_end_index"], **common)
            self.assertEqual(omitted["reason"], "closed source prefix omits an already observed callback")
            sealed = owner.seal_final()
            self.assertEqual([row["result"] for row in sealed], ["PASS","PASS"])
            self.assertGreater(owner.data["intents"][0]["sealed_event_end_index"], on["event_end_index"])
            for current, live in zip(owner.data["intents"], original):
                for key in ("closed_ns","response_deadline_ns","event_end_index","result"):
                    self.assertEqual(current[key], live[key])
                self.assertEqual(current["provisional_boundary"]["event_end_index"], live["event_end_index"])
            self.assertEqual(owner.data["final_source"]["sha256"], hashlib.sha256(path.read_bytes()).hexdigest())
            self.assertEqual(rig.inputs, [True,False])

    def test_whole_final_history_refuses_untimed_retirement_late_write_and_transient_nonowned_state(self):
        for defect in ("untimed_retirement","late13","rejected13","transient"):
            with self.subTest(defect=defect), tempfile.TemporaryDirectory() as directory:
                rig, owner = self.ready(directory)
                last = [row for row in rig.events if row.get("state")=="detector_command"][-1]
                when = owner.data["intents"][-1]["closed_ns"] + 10
                if defect == "untimed_retirement":
                    extra = [{"state":"session_transport","active":False}]
                elif defect in ("late13","rejected13"):
                    extra = [command(0x13, owner.original["userBytes"], owner.original, when, last["commandSequence"]+1)]
                    if defect == "rejected13":
                        extra[0]["accepted"] = False
                else:
                    changed = {**deepcopy(owner.original), "savedMainVolume":5}
                    extra = [command(0x01, (), changed, when, last["commandSequence"]+1),
                             command(0x01, (), owner.original, when+1, last["commandSequence"]+2)]
                self.finish(rig, extra=extra)
                with self.assertRaises(Incomplete):
                    owner.seal_final()
                self.assertNotEqual(owner.data.get("qualification_evidence"), "verified")

    def test_reply_after_original_close_is_not_admitted_by_final_sealing(self):
        with tempfile.TemporaryDirectory() as directory:
            rig, owner = self.ready(directory)
            on = owner.data["intents"][0]
            accepted = next(row for row in rig.events if row.get("state")=="notification_accepted"
                            and row.get("payloadHex", "")[6:8]=="17")
            accepted["hostMonotonicNs"] = on["closed_ns"]+1
            self.finish(rig)
            sealed = owner.seal_final()
            self.assertEqual(sealed[0]["result"], "INCOMPLETE")
            self.assertEqual(owner.data["intents"][0]["closed_ns"], on["closed_ns"])
            self.assertEqual(owner.data["qualification_evidence"], "unverified")

    def test_final_seal_never_promotes_an_originally_unverified_transaction(self):
        for status in ("not_verified", "verified"):
            with self.subTest(status=status), tempfile.TemporaryDirectory() as directory:
                rig, owner = self.ready(directory)
                owner.data["intents"][0].update(status=status, result={"result":"INCOMPLETE","reason":"original read failed"})
                self.finish(rig)
                sealed = owner.seal_final()
                self.assertEqual(sealed[0]["result"], "INCOMPLETE")
                self.assertEqual(owner.data["intents"][0]["status"], status)
                self.assertEqual(owner.data["intents"][0]["result"]["reason"], "original read failed")

    def test_missing_transaction_or_changed_final_artifact_cannot_produce_qualified_checks(self):
        for defect in ("missing_transaction", "changed_artifact", "conflicting_finished_hash"):
            with self.subTest(defect=defect), tempfile.TemporaryDirectory() as directory:
                rig, owner = self.ready(directory)
                if defect == "missing_transaction":
                    owner.data["intents"] = []
                    rig.events = rig.events[:4]
                _, path = self.finish(rig)
                if defect == "changed_artifact":
                    path.write_bytes(path.read_bytes() + b"\n")
                elif defect == "conflicting_finished_hash":
                    owner.data["source_finished"] = {"replay_sha256":"0"*64}
                with self.assertRaises(Incomplete):
                    owner.seal_final()

    def test_missing_false_or_duplicate_stopping_boundary_cannot_hide_normal_retirement(self):
        for defect in ("missing_active","false_active","duplicate"):
            with self.subTest(defect=defect), tempfile.TemporaryDirectory() as directory:
                rig, owner = self.ready(directory)
                stop={"state":"stopping"}
                if defect=="false_active":stop["sessionTransportActive"]=False
                extra=[{"state":"stopping","sessionTransportActive":True}] if defect=="duplicate" else []
                self.finish(rig, extra=extra, stop=stop)
                with self.assertRaises(Incomplete):
                    owner.seal_final()


if __name__ == "__main__":
    unittest.main()
