"""Offline negative controls for one selected reset, source graph and return owner."""
from copy import deepcopy
from contextlib import ExitStack
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

import behavior_bench as bench
import jbv1_dut_reset as c
from test_jbv1_background import MODEL, callback


BEFORE = {"git": "e720346", "image": "c9134a2c7", "mode": "normal", "boot": 42,
          "slot": 1, "persist": 4, "enabled": False, "busy": False}
AFTER = {**BEFORE, "boot": 43, "busy": True}
BOOT_TEXT = ("ESP-ROM:esp32s3-20210327\n"
    "rst:0x15 (USB_UART_CHIP_RESET),boot:0xa (SPI_FAST_FLASH_BOOT)\n"
    "BOOT bootId=43 uptimeMs=1 reset=USB git=e720346 image=c9134a2c7\n"
    "[Boot] Ready gate opened at 800 ms\n[Boot] setup total: 801 ms\n")


def graph():
    old = callback(1, 100)
    new = callback(2, 200)
    new["transportGeneration"] = 1
    return [old, {"state": "session_transport", "active": False},
            {"state": "session_transport", "active": True}, new,
            {"state": "stopping", "sessionTransportActive": True},
            {"state": "session_transport", "active": False}, {"state": "stopped"}]


RESET = {"before_event_count": 1, "request_before_ns": 110, "request_after_ns": 120}


class SourceTests(unittest.TestCase):
    def test_all_eight_defined_non_detector_headers_work_in_one_unchanged_reset_graph(self):
        literals = ("AAD0E6010162AB", "AAD1E6010163AB", "AAD2E6010164AB", "AAD3E6010165AB",
                    "AAD4E6010166AB", "AAD5E6010167AB", "AAD6E6010168AB", "AAD7E6010169AB")
        rows=[]
        for index, literal in enumerate(literals):
            row=callback(index+1,100+index)
            row.update(commandHex=literal,payloadHex="",accepted=False,rejectionReason="invalidRequestHeader")
            rows.append(row)
        new={**callback(9,200),"transportGeneration":1}
        rows += [{"state":"session_transport","active":False},{"state":"session_transport","active":True},new,
                 {"state":"stopping","sessionTransportActive":True},{"state":"session_transport","active":False},{"state":"stopped"}]
        result=c.source_history(rows,MODEL,{**RESET,"before_event_count":8},final=True)
        self.assertEqual([r["destination_id"] for r in result["non_target_rejections"]],list(range(8)))
        self.assertEqual(result["callbacks"],9)
        self.assertTrue(result["full_model_original"])

    def test_each_accessory_header_requires_rejection_and_preserved_framing_model_and_session(self):
        literals=("AAD0E6010162AB","AAD1E6010163AB","AAD2E6010164AB","AAD3E6010165AB",
                  "AAD4E6010166AB","AAD5E6010167AB","AAD6E6010168AB","AAD7E6010169AB")
        for literal in literals:
            for change in ("success","reason","payload","checksum","origin","model","generation","sequence"):
                rows=graph();rows[0].update(commandHex=literal,payloadHex="",accepted=False,rejectionReason="invalidRequestHeader")
                if change=="success":rows[0].update(accepted=True,rejectionReason=None)
                elif change=="reason":rows[0]["rejectionReason"]="unhandled"
                elif change=="payload":rows[0]["payloadHex"]="00"
                elif change in ("checksum","origin"):
                    packet=bytearray.fromhex(literal)
                    if change=="checksum":packet[-2]^=1
                    else:packet[2]=0xE4;packet[-2]=sum(packet[:-2])%256
                    rows[0]["commandHex"]=packet.hex().upper()
                elif change=="model":rows[0]["modelState"]["savedMainVolume"]=6
                elif change=="generation":rows[0]["transportGeneration"]=True
                else:rows[0]["commandSequence"]=True
                with self.subTest(literal=literal,change=change),self.assertRaises((c.Incomplete,c.BehaviorFailure)):
                    c.source_history(rows,MODEL,RESET,final=True)

    def test_exact_actual_concealed_display_version_probe_records_rejection_without_reply_claim(self):
        rows=graph()
        rows[0].update(commandHex="AAD0E6010162AB",payloadHex="",accepted=False,rejectionReason="invalidRequestHeader")
        result=c.source_history(rows,MODEL,RESET,final=True)
        self.assertEqual(result["non_target_rejections"][0]["commandHex"],"AAD0E6010162AB")
        self.assertIn("no response",result["non_target_rejections"][0]["scope"])
        self.assertTrue(result["full_model_original"])

    def test_target_da_unknown_malformed_and_wrong_reason_rejections_remain_unqualified(self):
        for patch in ({"commandHex":"AADAE601016CAB"},{"commandHex":"AAD8E601016AAB"},
                      {"commandHex":"AAD9E601016BAB"},{"commandHex":"AADBE601016DAB"},
                      {"commandHex":"AAD0E6010163AB"},{"payloadHex":"00"},
                      {"commandHex":"AAD0E4010160AB"},{"commandHex":"AAD0E7010163AB"},
                      {"rejectionReason":"unhandled"},{"accepted":0},{"commandID":True},
                      {"commandID":3},{"commandHex":"aad0e6010162ab"}):
            rows=graph();rows[0].update(commandHex="AAD0E6010162AB",payloadHex="",accepted=False,rejectionReason="invalidRequestHeader")
            rows[0].update(patch)
            with self.subTest(patch=patch),self.assertRaises(c.Incomplete):c.source_history(rows,MODEL,RESET,final=True)
        rows=graph();rows[0].update(commandHex="AAD0E6010162AB",payloadHex="",accepted=False,rejectionReason="invalidRequestHeader")
        rows[0]["modelState"]["savedMainVolume"]=6
        with self.assertRaises(c.BehaviorFailure):c.source_history(rows,MODEL,RESET,final=True)

    def test_exact_owned_outage_keeps_original_and_new_graph_separate(self):
        result = c.source_history(graph(), MODEL, RESET, final=True)
        self.assertEqual(result["original_generation"], 0)
        self.assertEqual(result["new_generation"], 1)
        self.assertEqual(result["outage_event_indices"], [1, 2])
        self.assertEqual(result["new_callback_index"], 3)
        self.assertTrue(c.source_history([callback(1, 100)], MODEL)["full_model_original"])

    def test_missing_extra_early_unclocked_and_reversed_outages_do_not_admit(self):
        for cause in ("no_intent", "early", "no_outage", "no_rejoin", "second_outage", "reversed", "wrong_generation", "old_after_new", "callback_in_outage", "bool_generation"):
            rows, reset = graph(), deepcopy(RESET)
            if cause == "no_intent": reset = None
            elif cause == "early": reset["before_event_count"] = 2
            elif cause == "no_outage": rows[1:3] = []
            elif cause == "no_rejoin": rows.pop(2)
            elif cause == "second_outage": rows.insert(4, {"state": "session_transport", "active": False})
            elif cause == "reversed": rows[1]["active"], rows[2]["active"] = True, False
            elif cause == "wrong_generation": rows[3]["transportGeneration"] = 2
            elif cause == "old_after_new": rows.insert(4, callback(3, 210))
            elif cause == "callback_in_outage": rows.insert(2, callback(2, 150)); rows[4]["commandSequence"] = 3
            elif cause == "bool_generation": rows[3]["transportGeneration"] = True
            with self.subTest(cause=cause), self.assertRaises(c.Incomplete):
                c.source_history(rows, MODEL, reset, final=True)

    def test_transient_restored_model_and_rejected_write_still_fail(self):
        for cause in ("volume", "saved", "bytes", "mode", "write", "rejected_write"):
            rows = graph()
            if cause == "volume": rows[3]["modelState"]["mainVolume"] = 6
            elif cause == "saved": rows[3]["modelState"]["savedMutedVolume"] = 1
            elif cause == "bytes": rows[3]["modelState"]["userBytes"][0] ^= 1
            elif cause == "mode": rows[3]["modelState"]["mode"] = 119
            else:
                rows[3] = {**rows[3], "commandID": 0x39, "accepted": cause != "rejected_write"}
            with self.subTest(cause=cause), self.assertRaises(c.BehaviorFailure):
                c.source_history(rows, MODEL, RESET, final=True)

    def test_final_boundary_cannot_hide_retirement_or_late_callback(self):
        for cause in ("inactive_stop", "no_stop", "duplicate_stop", "late_callback", "duplicate_terminal"):
            rows = graph()
            if cause == "inactive_stop": rows[-3]["sessionTransportActive"] = False
            elif cause == "no_stop": rows.pop(-3)
            elif cause == "duplicate_stop": rows.insert(-3, deepcopy(rows[-3]))
            elif cause == "late_callback": rows.insert(-1, {**callback(3, 300), "transportGeneration": 1})
            else: rows.append({"state": "stopped"})
            with self.subTest(cause=cause), self.assertRaises(c.Incomplete):
                c.source_history(rows, MODEL, RESET, final=True)

    def test_only_outage_loss_is_scoped_and_no_old_queue_survives_rejoin(self):
        rows = graph()
        rows.insert(2, {"state": "notification_skipped"})
        c.source_history(rows, MODEL, RESET, final=True)
        rows.insert(5, {"state": "notification_dropped"})
        with self.assertRaises(c.Incomplete): c.source_history(rows, MODEL, RESET, final=True)
        requested = {"state": "notification_requested", "globalTxSequence": 1,
                     "payloadHex": "AA", "characteristic": "B2CE"}
        rows = graph()
        rows.insert(1, requested)
        rows.insert(5, {**requested, "state": "notification_accepted", "hostMonotonicNs": 210})
        with self.assertRaises(c.BehaviorFailure): c.source_history(rows, MODEL, {**RESET,"before_event_count":2}, final=True)
        rows=graph();rows.insert(2,requested)
        rows.insert(5,{**requested,"state":"notification_accepted","hostMonotonicNs":210})
        with self.assertRaises(c.BehaviorFailure):c.source_history(rows,MODEL,RESET,final=True)


class UsbTests(unittest.TestCase):
    def rows(self, text=BOOT_TEXT):
        return [{"host_monotonic_ns": 150, "bytes_hex": text.encode().hex()}]

    def test_actual_reset_boot_identity_ready_setup_and_preserved_status_admit(self):
        self.assertEqual(c.usb_boot(self.rows(), RESET, BEFORE, AFTER)["result"], "PASS")

    def test_native_boot_mode_admits_observed_strap_value_without_fixed_enum(self):
        for value in (0xa, 0x2b, 0x0, 0x1234, 0xffff):
            text = BOOT_TEXT.replace("boot:0xa", f"boot:0x{value:x}")
            with self.subTest(value=value):
                admitted = c.usb_boot(self.rows(text), RESET, BEFORE, AFTER)
                self.assertEqual(admitted["result"], "PASS")
                self.assertEqual(admitted["rom_boot"], {
                    "reset_reason": 0x15, "reset_reason_name": "USB_UART_CHIP_RESET",
                    "strap_value": value, "strap_hex": f"0x{value:x}", "mode": "SPI_FAST_FLASH_BOOT"})

    def test_wrong_reason_mode_or_malformed_strap_cannot_be_normal_boot(self):
        replacements = (("rst:0x15", "rst:0x1"),
                        ("USB_UART_CHIP_RESET", "USB_JTAG_CHIP_RESET"),
                        ("SPI_FAST_FLASH_BOOT", "DOWNLOAD(USB/UART0)"),
                        ("SPI_FAST_FLASH_BOOT", "SPI_FLASH_BOOT"),
                        ("boot:0xa", "boot:0x"), ("boot:0xa", "boot:0x-1"),
                        ("boot:0xa", "boot:0xGG"), ("boot:0xa", "boot:0x02b"),
                        ("boot:0xa", "boot:0x10000"), ("boot:0xa", "boot:43"))
        for old, new in replacements:
            with self.subTest(new=new), self.assertRaises(c.Incomplete):
                c.usb_boot(self.rows(BOOT_TEXT.replace(old,new)), RESET, BEFORE, AFTER)
        reason = "rst:0x15 (USB_UART_CHIP_RESET),boot:0x2b (SPI_FAST_FLASH_BOOT)\n"
        for text in (BOOT_TEXT+reason, BOOT_TEXT.replace("BOOT ", reason+"BOOT ")):
            with self.subTest(text=text), self.assertRaises(c.Incomplete):
                c.usb_boot(self.rows(text), RESET, BEFORE, AFTER)

    def test_wrong_missing_duplicate_and_reordered_boot_evidence_refuses(self):
        for text in (BOOT_TEXT.replace("reset=USB", "reset=PANIC"), BOOT_TEXT+"BOOT bootId=44 git=e720346 image=c9134a2c7\n",
                     BOOT_TEXT.replace("USB_UART_CHIP_RESET", "POWERON_RESET"),
                     BOOT_TEXT.replace("[Boot] setup total: 801 ms\n", ""),
                     BOOT_TEXT.replace("[Boot] Ready gate opened at 800 ms", "[Boot] unexpected ready"),
                     BOOT_TEXT.replace("bootId=43", "bootId=42"), BOOT_TEXT+"ESP-ROM:esp32s3-20210327\n"):
            with self.subTest(text=text), self.assertRaises(c.Incomplete):
                c.usb_boot(self.rows(text), RESET, BEFORE, AFTER)
        for key, value in (("boot", 42), ("git", "1234567"), ("image", "123456789"), ("slot", 2), ("persist", 0), ("enabled", True)):
            with self.subTest(key=key), self.assertRaises(c.BehaviorFailure):
                c.usb_boot(self.rows(), RESET, BEFORE, {**AFTER,key:value})
        with self.assertRaises(c.BehaviorFailure): c.usb_boot(self.rows(BOOT_TEXT+"Guru Meditation Error\n"), RESET, BEFORE, AFTER)

    def test_usb_range_is_exact_preserved_bytes_not_later_cleanup_boots(self):
        with tempfile.TemporaryDirectory() as raw:
            root=Path(raw); path=root/"usb.ndjson"
            selected=json.dumps(self.rows()[0]).encode()+b"\n"
            path.write_bytes(b"old\n"+selected+b"later-cleanup\n")
            receipt={"path":path.name,"start":4,"end":4+len(selected),"sha256":hashlib.sha256(selected).hexdigest()}
            self.assertEqual(c.read_usb_range(root,receipt),self.rows())
            path.write_bytes(b"old\n"+selected.replace(b"150",b"151")+b"later-cleanup\n")
            with self.assertRaises(c.Incomplete):c.read_usb_range(root,receipt)


class ResetRuntimeTests(unittest.TestCase):
    def test_new_replay_detector_needs_selected_session_and_exact_return(self):
        from test_behavior_state import IDENTITY, USB_IDENTITY, profiles, snapshot

        with tempfile.TemporaryDirectory() as root:
            folder = Path(root)
            baseline = snapshot()
            journal = c.RecoveryJournal.create(folder, IDENTITY, baseline, profiles(), USB_IDENTITY)
            address, boot = "AA:BB:CC:00:00:03", AFTER["boot"]
            row = dict(address=address, name="", defaultProfile=0, connected=False)
            capture = dict(address=address, available=True,
                           provenance=dict(capturedBootId=boot, sessionGeneration=2, captureTimedOut=False))
            path = folder / f"replay-target-{boot}.json"
            c.atomic_json(path, capture)
            journal.admit_replay_target(capture, boot)
            observed = deepcopy(baseline)
            observed["devices"]["devices"].append(row)
            observed["devices"]["count"] += 1
            self.assertEqual(c._reset_settings(journal, observed, boot, address),
                             ([], None, {"temporary_replay_address": address}))
            self.assertIn(row, observed["devices"]["devices"])
            for selected, recorded_boot in ((None, boot), (address, boot - 1), ("AA:BB:CC:00:00:01", boot)):
                self.assertTrue(c._reset_settings(journal, observed, recorded_boot, selected)[0])
            c.atomic_json(path, dict(capture, provenance=dict(capture["provenance"], sessionGeneration=3)))
            with self.assertRaisesRegex(c.Incomplete, "admitted post-reset session"):
                c._reset_settings(journal, observed, boot, address)
            c.atomic_json(path, capture)
            changed = deepcopy(observed)
            changed["backup"]["brightness"] += 1
            self.assertEqual(c._reset_settings(journal, changed, boot, address)[0], ["backup.brightness"])
            changed = deepcopy(observed)
            changed["devices"]["devices"][-1]["defaultProfile"] = 1
            self.assertTrue(c._reset_settings(journal, changed, boot, address)[0])
            journal.save(restoration="verified", stage="restored")
            with self.assertRaisesRegex(c.Incomplete, "Missing temporary detector return"):
                c._reset_settings(journal, observed, boot, address, verify_return=True)
            receipt = dict(target=journal.value["replay_target"], row=row, capture_sha256=c.sha(path),
                           intent_ns=10, observed_ns=20, before=observed, after=baseline)
            c.atomic_json(folder / "temporary-detector.json", receipt)
            self.assertEqual(c._reset_settings(journal, observed, boot, address, verify_return=True)[0], [])
            c.atomic_json(folder / "temporary-detector.json", dict(receipt, after=observed))
            with self.assertRaisesRegex(c.Incomplete, "return differs"):
                c._reset_settings(journal, observed, boot, address, verify_return=True)

    def test_capture_retains_wrong_warning_but_requires_attachment_before_reset(self):
        from android import AndroidObservationDeadline
        from test_jbv1_bench import NS, observation

        def collect(*, connected=True, evidence_only=True):
            with tempfile.TemporaryDirectory() as raw:
                runner = SimpleNamespace(replay=None, pump=Mock(), wait=Mock())
                driver = SimpleNamespace(directory=Path(raw), session_id="run-one", boot_id="boot-one",
                    observations=[], observation_errors=[], semantic_click=Mock(return_value={"host_bounds_ns": [1, NS]}))
                def observe(label, *, deadline_ns):
                    if any(r["source_id"] == label for r in driver.observations):
                        raise AndroidObservationDeadline("insufficient_observer_budget")
                    initial = label == "initial_connected"
                    settled = label == "settled_before_dut_reset"
                    row = observation(label, (2 if initial else 6 if settled else 4)*NS,
                                      screen="v1", connected=initial or connected, has_alert=True, counter="1",
                                      frequency="34.700" if settled else "24.150", band="ka" if settled else "k")
                    row.update(package=c.j.PACKAGE, foreground_activity=c.j.PACKAGE+"/.V1Screen")
                    driver.observations.append(row)
                    return row
                driver.observe = observe
                with patch.object(c.time, "monotonic_ns", return_value=5*NS), \
                     patch.object(c.j, "_wait_phase", return_value={"accepted_ns": 3*NS}) as advance:
                    result, window = c._before_reset(runner, driver, evidence_only=evidence_only)
                    runner.wait.assert_called_once_with(1.2)
                    self.assertGreaterEqual(result["settled_witness"]["host_bounds_ns"][0], window[1])
                driver.semantic_click.assert_called_once()
                advance.assert_called_once_with(runner, 1, advance=True)
                return result

        result = collect()
        self.assertEqual(result["result"], "CAPTURED")
        self.assertEqual(result["witness"]["fields"]["frequency"], "24.150")
        self.assertEqual(result["settled_witness"]["fields"]["frequency"], "34.700")
        with self.assertRaises(c.Incomplete):
            collect(connected=False)
        with self.assertRaises(c.Incomplete):
            collect(evidence_only=False)

    def run_once(self, *, fail=False, first_status_lost=False):
        temporary=tempfile.TemporaryDirectory();self.addCleanup(temporary.cleanup)
        root=Path(temporary.name); (root/"jbv1").mkdir(); log=(root/"usb.ndjson").open("xb")
        self.addCleanup(log.close)
        owner=c.ResetOwner.__new__(c.ResetOwner)
        owner.path=root/c.OWNER;owner.data={};owner.proof={};owner.original=deepcopy(MODEL)
        serial=SimpleNamespace(setRTS=Mock())
        replay=SimpleNamespace(events=[callback(1,100)],poll=lambda:None,health_problem=lambda:"")
        reads=[]
        def status(**kwargs):
            reads.append(kwargs)
            if first_status_lost and len(reads)==1:raise c.TransportError("USB re-enumerating")
            row={"host_monotonic_ns":c.time.monotonic_ns(),"bytes_hex":BOOT_TEXT.encode().hex()}
            log.write(json.dumps(row).encode()+b"\n");log.flush()
            return deepcopy(AFTER)
        owner.runner=SimpleNamespace(directory=root,link=SimpleNamespace(serial=serial,log=log),
            replay=replay,camera=None,device=SimpleNamespace(status=status))
        owner.source=lambda:None
        def factory(handle):
            self.assertIs(handle,serial)
            def reset():
                saved=json.loads(owner.path.read_text())
                self.assertEqual(saved["reset"]["attempts"],1)
                if fail:raise OSError("lost USB control reply")
            return reset,{"strategy":"fixture"}
        result=owner.reset_once(BEFORE,reset_factory=factory)
        log.close()
        return owner,result,serial

    def test_reset_intent_precedes_existing_handle_action_and_never_repeats(self):
        owner,result,serial=self.run_once()
        self.assertEqual(result,AFTER)
        self.assertEqual(owner.data["reset"]["state"],"fresh_boot_verified")
        serial.setRTS.assert_not_called()
        with self.assertRaises(c.Incomplete):owner.reset_once(BEFORE,reset_factory=Mock())

    def test_partial_reset_is_not_repeated_one_low_only_release_then_actual_boot_resolves(self):
        owner,result,serial=self.run_once(fail=True)
        self.assertEqual(result,AFTER)
        self.assertEqual(owner.data["reset"]["transport_outcome"],"uncertain")
        self.assertEqual(owner.data["reset"]["release_only"]["outcome"],"released")
        serial.setRTS.assert_called_once_with(False)

    def test_existing_usb_client_transport_timeout_is_observed_without_reset_retry(self):
        owner,result,serial=self.run_once(first_status_lost=True)
        self.assertEqual(result,AFTER)
        self.assertEqual(owner.data["reset"]["attempts"],1)
        serial.setRTS.assert_not_called()

    def test_cancellation_after_high_releases_exact_handle_once_and_preserves_original(self):
        self.cancelled_reset()

    def test_release_journal_failure_cannot_hold_high_or_mask_original_cancellation(self):
        self.cancelled_reset(journal_full=True)

    def cancelled_reset(self, *, journal_full=False):
        with tempfile.TemporaryDirectory() as raw:
            root=Path(raw);(root/"jbv1").mkdir()
            with (root/"usb.ndjson").open("xb") as log:
                owner=c.ResetOwner.__new__(c.ResetOwner)
                owner.path=root/c.OWNER;owner.data={};owner.proof={};owner.source=lambda:None
                serial=SimpleNamespace(setRTS=Mock())
                status=Mock()
                owner.runner=SimpleNamespace(directory=root,link=SimpleNamespace(serial=serial,log=log),
                    replay=SimpleNamespace(events=[callback(1,100)],poll=Mock()),camera=None,device=SimpleNamespace(status=status))
                cancellation=KeyboardInterrupt("owned cancellation")
                def factory(handle):
                    self.assertIs(handle,serial)
                    def reset():
                        serial.setRTS(True)
                        raise cancellation
                    return reset, {"strategy":"fixture"}
                actual_save=owner.save
                calls=[]
                def save():
                    calls.append(None)
                    if journal_full and len(calls)==2:raise OSError("journal full")
                    actual_save()
                owner.save=save
                with self.assertRaises(KeyboardInterrupt) as caught:
                    owner.reset_once(BEFORE,reset_factory=factory)
                self.assertIs(caught.exception,cancellation)
                self.assertEqual(serial.setRTS.call_args_list,[unittest.mock.call(True),unittest.mock.call(False)])
                status.assert_not_called();owner.runner.replay.poll.assert_not_called()
                record=json.loads(owner.path.read_text())["reset"]
                self.assertEqual(record["attempts"],1)
                self.assertEqual(record["release_only"]["outcome"],"released")
                self.assertLessEqual(record["request_before_ns"],record["request_after_ns"])


class JoinTests(unittest.TestCase):
    def fixture(self):
        from test_jbv1_live_interruption import JoinTests as PriorFixture
        from test_jbv1_bench import phase_events
        proof,owner,events,controls=PriorFixture().fixture()
        ms=1_000_000
        owner["original_model"]=deepcopy(MODEL)
        owner["process_reads"][0].update(host_start_ns=102*ms,host_end_ns=103*ms)
        owner["inputs"][0].update(request_before_ns=104*ms,request_after_ns=105*ms)
        split=next(n for n,e in enumerate(events) if e.get("expected",{}).get("phase")=="external_2")
        prefix=[callback(1,ms//4),*events[:split]]
        new={**callback(2,96*ms+500_000),"transportGeneration":1}
        repeated=phase_events(1,97*ms)
        for row in repeated:row["stimulusSequence"]=8
        reset={"attempts":1,"state":"fresh_boot_verified","before_event_count":len(prefix),
               "request_before_ns":95*ms,"request_after_ns":96*ms}
        events=[*prefix,{"state":"session_transport","active":False},
                {"state":"session_transport","active":True},new,*repeated,*events[split:]]
        # Supply actual globally ordered request identities, not accepted-only rows.
        queued=[];tx=0
        for row in events:
            if row.get("state")=="notification_accepted":
                tx+=1;row["globalTxSequence"]=tx
                queued.append({**row,"state":"notification_requested","hostMonotonicNs":row["hostMonotonicNs"]-1})
            queued.append(row)
        events=queued
        reset["before_event_count"]=next(n for n,e in enumerate(events) if e.get("state")=="session_transport")
        events += [{"state":"stopping","sessionTransportActive":True},
                   {"state":"session_transport","active":False},{"state":"stopped"}]
        owner["reset"]=reset
        start=c.source_history(events,MODEL,reset,final=True)["new_callback_index"]
        proof["rejoined_original_warning"]=c.j.accepted_phase(events[start:],1)
        proof["stopped_phases"]=[{"index":i,"before":owner["process_reads"][3+(i-2)*2],
             "phase":{**c.j.accepted_phase(events,i),"control":controls[i-1]},
             "after":owner["process_reads"][4+(i-2)*2]} for i in (2,3)]
        return proof,owner,events,controls

    def test_complete_new_boot_graph_controls_owned_lifecycle_and_new_warning_join(self):
        proof,owner,events,controls=self.fixture()
        self.assertEqual(c.causal_joins(proof,owner,events,controls)[3]["expected"]["frequency"],"34.850")

    def test_delivery_can_finish_before_host_records_write_completion(self):
        proof, owner, events, controls = self.fixture()
        for row in proof["stopped_phases"]:
            control = controls[row["index"] - 1]
            control["request_after_ns"] = row["phase"]["accepted_ns"] + 3_623_000
        self.assertEqual(c.causal_joins(proof, owner, events, controls)[3]["expected"]["frequency"], "34.850")

    def test_stopped_reads_must_bound_both_write_and_delivery(self):
        for index in (2, 3):
            for fault in ("early write", "late write", "late delivery", "different record"):
                proof, owner, events, controls = self.fixture()
                row = proof["stopped_phases"][index - 2]
                control = controls[index - 1]
                if fault == "early write":
                    control["request_before_ns"] = row["before"]["host_end_ns"] - 1
                elif fault == "late write":
                    control["request_after_ns"] = row["after"]["host_start_ns"] + 1
                elif fault == "late delivery":
                    row["after"]["host_start_ns"] = row["phase"]["accepted_ns"] - 1
                else:
                    row["phase"]["accepted_ns"] += 1
                with self.subTest(index=index, fault=fault), self.assertRaises(c.Incomplete):
                    c.causal_joins(proof, owner, events, controls)

    def test_cached_rejoin_stale_ui_wrong_process_or_unbound_control_cannot_pass(self):
        for cause in ("cached_rejoin","missing_stopped","unknown_pid","wrong_boot","repeated_reset","bad_native","wrong_control","old_ui"):
            proof,owner,events,controls=self.fixture()
            if cause=="cached_rejoin":proof["rejoined_original_warning"]=c.j.accepted_phase(events,1)
            elif cause=="missing_stopped":proof["stopped_phases"].pop()
            elif cause=="unknown_pid":owner["process_reads"][0]["pid"]=123
            elif cause=="wrong_boot":owner["process_reads"][6]["boot_id"]="other"
            elif cause=="repeated_reset":owner["reset"]["attempts"]=2
            elif cause=="bad_native":proof["android_actions"][-1]["control_receipt"]["accepted"]=False
            elif cause=="wrong_control":controls[2]["request_before_ns"]=1
            else:proof["android_observations"][-1]["fields"]["frequency"]="34.700"
            with self.subTest(cause=cause),self.assertRaises((c.Incomplete,c.BehaviorFailure)):
                c.causal_joins(proof,owner,events,controls)


class EntryTests(unittest.TestCase):
    def test_capture_does_not_claim_the_fresh_warning_passed(self):
        self.assertEqual({row["check"] for row in c.collection_checks(evidence_only=True)},
                         {c.BOOT,c.SOURCE,c.SETTINGS})

    def test_actual_runner_aggregates_collector_analysis_and_return_names_exactly_once(self):
        from test_behavior_bench import Fixture, IDENTITY
        with tempfile.TemporaryDirectory() as raw:
            root=Path(raw);fixture=Fixture(root,suite="jbv1-dut-reset")
            args=SimpleNamespace(command="run",base_url="http://localhost:18765",port=None,
                git=IDENTITY["git"],image=IDENTITY["image"],suite="jbv1-dut-reset",tolerance=.35,ssid="Fixture",headed=False)
            def collect(runner):
                (root/c.j.RECOVERY_FILE).write_text("{}")
                runner.checks.extend(c.collection_checks())
                return []
            def restore(runner):
                runner.checks.append({"check":"jbv1_android_restoration","result":"PASS"})
            with ExitStack() as stack:
                for name,value in (("HttpDevice",fixture.Http),("LoggedLink",fixture.Link),
                                   ("CaptureSession",fixture.Camera),("BrowserDriver",fixture.Browser),
                                   ("required_checks",lambda suite:c.CHECKS),("progress",lambda _:None)):
                    stack.enter_context(patch.object(bench,name,value))
                stack.enter_context(patch.object(bench.usb,"Device",fixture.Device))
                stack.enter_context(patch.object(bench.Runner,"wait",lambda *_:None))
                stack.enter_context(patch.object(c,"run_reset",side_effect=collect))
                stack.enter_context(patch.object(c,"analyze_reset",side_effect=lambda _:c.physical_check("PASS",[])))
                stack.enter_context(patch.object(c.j,"restore_android",side_effect=restore))
                result=bench.Runner(args,root).execute()
            self.assertEqual(result["result"],"PASS",result)
            self.assertEqual(result["restoration"],"verified")
            names=[r["check"] for r in result["checks"]]
            self.assertEqual(set(names),c.CHECKS)
            self.assertEqual(len(names),len(c.CHECKS))



class SourceStartupTests(unittest.TestCase):
    def test_readiness_failure_with_uncertain_finish_keeps_source_owner_before_default_app_stop(self):
        import jbv1_fixture
        with tempfile.TemporaryDirectory() as raw:
            directory=Path(raw);body=directory/"jbv1";body.mkdir()
            selected=directory/"model.json";selected.write_text(json.dumps(MODEL))
            args=SimpleNamespace(detector_model=str(selected),replay_executable="fixture",android_serial="fixture",adb="adb",android_observer_apk_sha256="a"*64)
            runner=SimpleNamespace(directory=directory,args=args,plan={},expected={"git":"fixture","image":"fixture"},replay=None,pump=Mock())
            jbv1_fixture.copy_model(runner,"jbv1-dut-reset",loader=c.load_reset_model)
            runner.http=SimpleNamespace(request=lambda endpoint:{"alertVolumeFadeEnabled":False,"speedMuteEnabled":False,"stealthEnabled":False},display=lambda:{})
            runner.mode=lambda _:BEFORE
            driver=SimpleNamespace(device=Mock(),session_id="fixture",boot_id="b",observations=[],actions=[],observation_errors=[])
            proof={"original_process":{"pid":100},"collection_completed":False}
            class Replay:
                def __init__(self, executable, out_dir, *args, **kwargs):
                    self.out_dir=Path(out_dir);self.out_dir.mkdir();self.events=[callback(1,100)]
                def start(self):
                    owner=json.loads((directory/c.OWNER).read_bytes())
                    assert owner["source_started"] is True and owner["restoration"]=="required"
                def release_after_idle(self,*args,**kwargs):raise c.Incomplete("fixture readiness unknown")
                def finish(self,completed):
                    for name in ("v1replay.log","replay_scenario.json","launch-intent.json"):(self.out_dir/name).write_text("{}")
                    result={"graceful_stop_confirmed":False,"events":self.events}
                    (self.out_dir/"behavior_replay_result.json").write_text(json.dumps(result));return result
            with patch.object(c.app,"prepare",return_value=(body,driver,proof,2_000_000)) as prepare, patch.object(c,"ReplaySession",Replay):
                with self.assertRaisesRegex(c.Incomplete,"readiness unknown"):c._run_reset(runner,MODEL)
            self.assertEqual(prepare.call_args.kwargs,{"startup_file":c.STARTUP})
            owner=json.loads((directory/c.OWNER).read_bytes())
            self.assertTrue(owner["source_started"])
            self.assertEqual(owner["restoration"],"required")
            self.assertIsNotNone(runner.replay)
            (directory/c.STARTUP).write_text(json.dumps({"state":"Main_and_process_verified","pid":100}))
            (directory/c.j.RECOVERY_FILE).write_text(json.dumps({"schema":1,"identity":c.j._identity(runner.expected),"package":c.j.PACKAGE,
                "baseline":{"connected":False,"foreground_activity":c.j.PACKAGE+"/.MainActivity"},"settings_intents":[]}))
            (directory/c.j.AWAKE_FILE).write_text("{}")
            with patch.object(c.j,"_restore_awake") as awake, patch.object(c.AndroidDevice,"select") as select:
                with self.assertRaises(c.Incomplete):c.j.restore_android(runner)
                select.assert_not_called();awake.assert_called_once()

    def test_actual_native_reset_callable_is_reused_without_a_second_serial_owner(self):
        from run_window import native_usb_reset_strategy
        self.assertIs(c.native_usb_reset_strategy,native_usb_reset_strategy)


if __name__ == "__main__":
    unittest.main()
