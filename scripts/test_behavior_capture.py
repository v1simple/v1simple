#!/usr/bin/env python3
"""Host-only failure-boundary tests; no camera, serial, BLE or DUT is opened."""
from __future__ import annotations

import json
import hashlib
from copy import deepcopy
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
import behavior_capture as subject
import camera_capture
import camera_timing


def clear_event(when=1_000_000_000):
    return {"state": "notification_accepted", "characteristic": "B2CE",
            "payloadHex": "AAD8EA430800000000000000B7AB", "hostMonotonicNs": when,
            "globalTxSequence": 3}


def idle_event(when=1_010_000_000):
    return {**clear_event(when), "payloadHex": "AAD8EA310977770000000C0440E4AB", "globalTxSequence": 4}


class Clock:
    def __init__(self):
        self.now = 1.0

    def __call__(self):
        return self.now

    def sleep(self, delay):
        self.now += delay


class Lease:
    def __init__(self):
        self.fd = None
        self.closed = False

    def __enter__(self):
        self.fd = os.open(os.devnull, os.O_RDONLY)
        return self

    def __exit__(self, *args):
        if self.fd is not None:
            os.close(self.fd)
            self.fd = None
        self.closed = True


class Process:
    def __init__(self, command, **kwargs):
        self.command, self.output = command, kwargs["stdout"]
        self.code = None
        self.stop_count = 0

    def feed(self, *events):
        for event in events:
            self.output.write(b"V1REPLAY_EVENT " + json.dumps(event).encode() + b"\n")
        self.output.flush()

    def poll(self):
        return self.code

    def send_signal(self, sig):
        self.stop_count += 1
        self.feed({"state": "stopped"})
        self.code = 0

    def wait(self, timeout):
        return self.code


def delivery_fixture(path, runs=1):
    """Resolved two-row seed then one-row release, with independent accept times."""
    row = {"band": "K", "bandMask": 4, "frequencyMHz": 24150, "strength": 6,
           "direction": "FRONT", "directionMask": 1, "priority": True, "junk": False}
    secondary = {**row, "band": "X", "frequencyMHz": 10525, "priority": False}
    document = {"schemaVersion": 2, "origin": "synthetic_bench", "samples": [
        {"sourceIndex": 0, "offsetSeconds": 0.0, "phase": "seed", "muted": False,
         "alerts": [row, secondary]},
        {"sourceIndex": 1, "offsetSeconds": 1.0, "phase": "release", "muted": False, "alerts": [row]}]}
    raw = json.dumps(document).encode()
    path.write_bytes(raw)
    digest = hashlib.sha256(raw).hexdigest()
    events = [
        {"state": "scenario_resolved", "sha256": digest, "byteCount": len(raw),
         "sampleCount": 2, "origin": "synthetic_bench"},
        {"state": "configured", "scenarioSha256": digest, "totalSamples": 2,
         "scenarioOrigin": "synthetic_bench", "blinkProfile": "steady"}]
    global_sequence = 0
    for run in range(runs):
        for sample in document["samples"]:
            sequence = run * 2 + sample["sourceIndex"] + 1
            when = sequence * 1_000_000_000
            rows = sample["alerts"]
            notifications = []
            for ordinal in range(len(rows) + 1):
                is_row = ordinal < len(rows)
                payload = bytes([0xAA, 0xD8, 0xEA, 0x43 if is_row else 0x31, 8,
                                 (ordinal + 1) * 16 + len(rows), 0, 0, 0, 0, 0, 0])
                payload += bytes([sum(payload) % 256, 0xAB])
                notifications.append({"ordinal": ordinal, "channel": "display_short",
                    "kind": "alert_row" if is_row else "display_frame", "bytesHex": payload.hex(),
                    "alertRowIndex": ordinal + 1 if is_row else None,
                    "alertRowCount": len(rows) if is_row else None})
            expected = {"phase": sample["phase"], "muted": False, "displayOn": True,
                        "arrowBlink": False, "bandBlink": False, "alerts": [
                            {**{key: value for key, value in row.items() if key not in ("strength", "directionMask")},
                             "bars": row["strength"]} for row in rows]}
            events.append({"state": "stimulus_requested", "stimulusSequence": sequence,
                           "sourceIndex": sample["sourceIndex"], "requestedHostMonotonicNs": when,
                           "replayOffsetSeconds": sample["offsetSeconds"], "expected": expected,
                           "notifications": notifications})
            for notification in notifications:
                global_sequence += 1
                payload = bytes.fromhex(notification["bytesHex"])
                events.append({"state": "notification_accepted", "stimulusSequence": sequence,
                    "emissionOrdinal": notification["ordinal"], "globalTxSequence": global_sequence,
                    "characteristic": "B2CE", "payloadHex": payload.hex(),
                    "payloadSha256": hashlib.sha256(payload).hexdigest(),
                    "hostMonotonicNs": when + (notification["ordinal"] + 1) * 10_000_000})
        events.append({"state": "complete"})
    return {"lifecycle_completed": True, "events": events, "complete_count": runs}


class DeliveryTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.path = Path(self.tmp.name) / "scenario.json"
        self.result = delivery_fixture(self.path)

    def verify(self, result=None):
        return subject.verified_replay_delivery(self.result if result is None else result, self.path)

    def test_complete_delivery_uses_final_accepted_row_not_request_or_display(self):
        verified = self.verify()
        self.assertEqual(verified["requested_stimuli"], 2)
        self.assertEqual(verified["accepted_notifications"], 5)
        self.assertEqual(verified["phase_intervals"][0]["start_ns"], 1_020_000_000)
        self.assertEqual(verified["phase_intervals"][0]["request_start_ns"], 1_000_000_000)
        self.assertEqual(verified["phase_intervals"][1]["start_ns"], 2_010_000_000)
        self.assertFalse(verified["notification_acceptance_is_dut_ack"])

    def test_restart_requires_two_complete_authored_runs(self):
        self.result = delivery_fixture(self.path, 2)
        verified = self.verify()
        self.assertEqual(verified["completed_runs"], 2)
        self.assertEqual([row["run_index"] for row in verified["phase_intervals"]], [0, 0, 1, 1])
        self.result["events"] = [event for event in self.result["events"]
                                 if not (event.get("state") == "stimulus_requested"
                                         and event["stimulusSequence"] == 4)]
        with self.assertRaisesRegex(subject.CaptureError, "truncated"):
            self.verify()

    def test_wrong_scenario_hash_is_rejected_before_acceptance(self):
        self.path.write_bytes(self.path.read_bytes() + b" ")
        with self.assertRaisesRegex(subject.CaptureError, "hash/count/origin"):
            self.verify()

    def test_missing_duplicate_mismatched_and_skipped_acceptance_cannot_pass(self):
        position = next(index for index, event in enumerate(self.result["events"])
                        if event.get("state") == "notification_accepted")
        for failure in ("missing", "duplicate", "bytes", "channel", "skip", "hash"):
            result = deepcopy(self.result)
            event = result["events"][position]
            if failure == "missing":
                del result["events"][position]
            elif failure == "duplicate":
                result["events"].insert(position, deepcopy(event))
            elif failure == "bytes":
                event["payloadHex"] = clear_event()["payloadHex"]
            elif failure == "channel":
                event["characteristic"] = "B4E0"
            elif failure == "skip":
                event["state"] = "notification_skipped"
            else:
                event["payloadSha256"] = "wrong"
            with self.subTest(failure=failure), self.assertRaises(subject.CaptureError):
                self.verify(result)

    def test_filtered_authored_alerts_and_incomplete_table_cannot_pass(self):
        request = next(event for event in self.result["events"] if event.get("state") == "stimulus_requested")
        request["expected"]["alerts"].pop()
        with self.assertRaisesRegex(subject.CaptureError, "filtered"):
            self.verify()
        self.result = delivery_fixture(self.path)
        request = next(event for event in self.result["events"] if event.get("state") == "stimulus_requested")
        request["notifications"].pop(0)
        with self.assertRaisesRegex(subject.CaptureError, "complete alert table"):
            self.verify()

    def test_untagged_terminal_clear_is_not_mistaken_for_authored_delivery(self):
        terminal = clear_event(3_000_000_000)
        terminal["globalTxSequence"] = 6
        self.result["events"].append(terminal)
        self.assertEqual(self.verify()["accepted_notifications"], 5)
        terminal["stimulusSequence"] = 99
        terminal["emissionOrdinal"] = 0
        with self.assertRaisesRegex(subject.CaptureError, "unknown planned"):
            self.verify()


class CaptureTests(unittest.TestCase):
    def test_extended_controls_keep_the_live_alert_for_the_declared_case_budget(self):
        original = subject.jbv1_scenario()["samples"]
        extended = subject.jbv1_scenario(live_seconds=600)["samples"]
        self.assertEqual(len(original),7*360)
        self.assertEqual([sum(row["phaseIndex"] == index for row in extended) for index in range(7)],
                         [360,1800,360,360,360,360,360])
        self.assertTrue(all(abs(right["offsetSeconds"]-left["offsetSeconds"]-1/3)<1e-10
                            for left,right in zip(extended,extended[1:])))
        self.assertTrue(all(row["active"] and row["frequencyGHz"] == 34.7
                            for row in extended if row["phaseIndex"] == 1))
        with self.assertRaises(ValueError):
            subject.jbv1_scenario(live_seconds=119)

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.executable = self.root / "v1replay"
        self.executable.write_text("fixture")
        self.executable.chmod(0o700)
        self.clock = Clock()
        self.lease = Lease()
        self.sessions = []

    def tearDown(self):
        for session in self.sessions:
            session.finish(False)
        self.tmp.cleanup()

    def replay(self, scenario="clearance", factory=Process):
        session = subject.ReplaySession(self.executable, self.root / f"run-{len(self.sessions)}",
            scenario, lease_factory=lambda: self.lease, process_factory=factory,
            clock=self.clock, sleep=self.clock.sleep)
        self.sessions.append(session)
        session.start()
        return session

    def ready(self, session):
        session.process.feed({"state": "session_transport", "active": True},
                             {"state": "stimulus_requested", "requestedHostMonotonicNs": 900_000_000,
                              "sourceIndex": 15, "expected": {"phase": "external"}}, clear_event(), idle_event(),
                             {"state": "complete"})
        session.wait_complete(1)

    def jbv1(self, scenario="jbv1"):
        from test_behavior_audio_runner import capture_replies
        session = subject.ReplaySession(self.executable, self.root / f"jbv1-{len(self.sessions)}",
            scenario, authored=(subject.jbv1_timing_scenario() if scenario == "jbv1-timing" else
                                subject.jbv1_programming_scenario() if scenario == "jbv1-programming" else
                                subject.jbv1_scenario()),
            lease_factory=Lease, process_factory=Process,
            clock=self.clock, sleep=self.clock.sleep)
        self.sessions.append(session)
        session.start()
        session.process.output.write("paused\nreqStartAlertData — alert table enabled\n".encode())
        session.process.feed({"state": "session_transport", "active": True}, idle_event(),
                             *capture_replies(4, 1_000_000_000))
        return session

    def test_programming_source_is_finite_clear_and_retains_the_hidden_accessory_link(self):
        session=self.jbv1("jbv1-programming")
        self.assertIn("--hide-after-subscribe",session.process.command)
        self.assertNotIn("--quiet-after-complete",session.process.command)
        samples=json.loads((session.out_dir/"jbv1-programming-input.json").read_text())["samples"]
        self.assertEqual([r["offsetSeconds"] for r in samples],[0,1/3,2/3,1])
        self.assertTrue(all(r["active"] is False and r["muteState"]=="off" for r in samples))
        with mock.patch.object(subject.os,"write",return_value=1) as write:
            released=session.release_after_idle(3,timeout_s=1)
        self.assertGreaterEqual(released["release_before_ns"]-released["idle_started_ns"],3_000_000_000)
        write.assert_called_once_with(session.master_fd,b" ")
        session.process.feed({"state":"complete"})
        self.assertEqual(session.wait_complete(1)["state"],"complete")
        result=session.finish(True)
        self.assertTrue(result["lifecycle_completed"])
        self.assertEqual(result["completion_kind"],"authored_timeline")
        self.assertFalse(result["controlled_phases_completed"])
        self.assertFalse(result["fixed_train_completed"])

    def test_programming_source_cannot_borrow_completion_from_an_unfinished_timeline(self):
        result=self.jbv1("jbv1-programming").finish(True)
        self.assertFalse(result["lifecycle_completed"])
        self.assertFalse(result["authored_timeline_completed"])

    def jbv1_phase(self, session, index, *, final_display=True, sequence=None, muted=False):
        self.clock.now += .1
        when = round(self.clock() * 1e9)
        sequence = index+1 if sequence is None else sequence
        session.process.feed({"state": "stimulus_requested", "stimulusSequence": sequence,
            "requestedHostMonotonicNs": when, "sourceIndex": index * 360,
            "expected": {"phase": f"external_{index}", "muted": muted,
                         "alerts": [] if index % 2 == 0 else ["active"]}})
        if index == 6:
            session.process.feed({**clear_event(when + 10_000_000), "stimulusSequence": sequence,
                                  "emissionOrdinal": 0})
            if final_display:
                session.process.feed({**idle_event(when + 20_000_000), "stimulusSequence": sequence,
                                      "emissionOrdinal": 1})
        session.poll()

    def test_jbv1_uses_distinct_authored_input_and_observed_phase_controls(self):
        session = self.jbv1()
        command = session.process.command
        self.assertIn("--paused", command)
        self.assertIn("--hide-after-subscribe", command)
        self.assertIn("jbv1-input.json", Path(command[command.index("--scenario") + 1]).name)
        authored = json.loads((session.out_dir / "jbv1-input.json").read_text())
        self.assertEqual(len(authored["samples"]), 2520)
        self.assertEqual([(sample["active"], sample["band"], sample["frequencyGHz"])
                          for sample in authored["samples"][::360]],
                         [(False, "Ka", 34.7), (True, "Ka", 34.7), (False, "Ka", 34.7),
                          (True, "Ka", 34.85), (False, "K", 24.15), (True, "Ka", 34.7),
                          (False, "Ka", 34.7)])
        with self.assertRaisesRegex(subject.CaptureError, "released"):
            session.next_change()
        with mock.patch.object(subject.os, "write", return_value=1) as write:
            released = session.release_after_idle(3, timeout_s=1)
            self.assertGreaterEqual(released["release_before_ns"] - released["idle_started_ns"], 3_000_000_000)
            write.assert_called_once_with(session.master_fd, b" ")
            self.jbv1_phase(session, 0)
            for phase in range(1, 7):
                bracket = session.next_change()
                self.assertEqual(bracket["expected_phase"], f"external_{phase}")
                self.assertLessEqual(bracket["request_before_ns"], bracket["request_after_ns"])
                self.assertEqual(bracket["after_stimulus_sequence"], phase)
                write.assert_called_with(session.master_fd, b".")
                with self.assertRaisesRegex(subject.CaptureError, "unobserved"):
                    session.next_change()
                self.jbv1_phase(session, phase)
        result = session.finish(True)
        self.assertTrue(result["lifecycle_completed"])
        self.assertTrue(result["controlled_phases_completed"])
        self.assertFalse(result["authored_timeline_completed"])
        self.assertEqual(result["completion_kind"], "controlled_phases")
        self.assertEqual(len(result["control_requests"]), 6)

    def test_jbv1_cannot_complete_without_final_accepted_display(self):
        session = self.jbv1()
        with mock.patch.object(subject.os, "write", return_value=1):
            session.release_after_idle(3, timeout_s=1)
            self.jbv1_phase(session, 0)
            for phase in range(1, 7):
                session.next_change()
                self.jbv1_phase(session, phase, final_display=False)
        result = session.finish(True)
        self.assertFalse(result["lifecycle_completed"])
        self.assertFalse(result["controlled_phases_completed"])
        self.assertTrue(result["graceful_stop_confirmed"])

    def muted_fixture(self, phase=1):
        session = self.jbv1()
        with mock.patch.object(subject.os, "write", return_value=1):
            session.release_after_idle(3, timeout_s=1)
            self.jbv1_phase(session, 0)
            for index in range(1, phase + 1):
                session.next_change()
                self.jbv1_phase(session, index, muted=True)
        return session

    def test_fixture_mute_reset_has_durable_preinput_intent_and_separate_once_only_receipt(self):
        session = self.muted_fixture()
        source = deepcopy(session.events[-1])
        controls = deepcopy(session.control_requests)
        def write(fd, value):
            self.assertEqual((fd, value), (session.master_fd, b"m"))
            intent = json.loads((session.out_dir / "fixture-soft-mute-recovery-intent.json").read_text())
            self.assertEqual(intent["write_attempts"], 0)
            self.assertEqual(intent["transport_outcome"], "not_dispatched")
            self.assertEqual(intent["source_stimulus"], source)
            self.assertEqual(intent["scope"], "recovery_only_not_app_command")
            self.clock.now += .001
            return 1
        with mock.patch.object(subject.os, "write", side_effect=write) as dispatch:
            receipt = session.reset_fixture_soft_mute()
            dispatch.assert_called_once()
            with self.assertRaisesRegex(subject.CaptureError, "cannot be retried"):
                session.reset_fixture_soft_mute()
            dispatch.assert_called_once()
        self.assertEqual(receipt["transport_outcome"], "command_written")
        self.assertEqual(receipt["write_attempts"], 1)
        self.assertEqual(receipt["bytes_written"], 1)
        self.assertIs(receipt["app_command_emitted"], False)
        self.assertEqual(receipt["before_event_count"], receipt["after_event_count"])
        self.assertLess(receipt["request_before_ns"], receipt["request_after_ns"])
        self.assertEqual(json.loads(Path(receipt["receipt_path"]).read_text()), receipt)
        self.assertEqual(session.control_requests, controls)
        self.assertEqual(session.events[-1], source)
        self.assertEqual(session.finish(False)["fixture_recovery_requests"], [receipt])

    def test_fixture_mute_reset_only_accepts_released_muted_live_owned_supported_phases(self):
        for phase in (1, 2, 3):
            session = self.muted_fixture(phase)
            with mock.patch.object(subject.os, "write", return_value=1) as write:
                self.assertEqual(session.reset_fixture_soft_mute()["source_phase"], f"external_{phase}")
                write.assert_called_once_with(session.master_fd, b"m")
        for condition in ("unreleased", "phase", "not_muted", "inactive", "exited", "no_pty",
                          "authored_muted", "missing_sequence", "future_request", "existing_intent", "timing"):
            with self.subTest(condition=condition):
                session = self.muted_fixture()
                if condition == "unreleased": session._released = False
                elif condition == "phase": self.jbv1_phase(session, 4, muted=True)
                elif condition == "not_muted": self.jbv1_phase(session, 1, muted=False)
                elif condition == "inactive": session.process.feed({"state": "session_transport", "active": False})
                elif condition == "exited": session.process.code = 2
                elif condition == "no_pty":
                    os.close(session.master_fd)
                    session.master_fd = None
                elif condition == "authored_muted": session.authored["samples"][0]["muteState"] = "on"
                elif condition == "missing_sequence": session.events[-1].pop("stimulusSequence")
                elif condition == "future_request": session.events[-1]["requestedHostMonotonicNs"] = round((self.clock()+10)*1e9)
                elif condition == "existing_intent": (session.out_dir / "fixture-soft-mute-recovery-intent.json").write_text("{}")
                elif condition == "timing": session.scenario = "jbv1-timing"
                with mock.patch.object(subject.os, "write") as write, self.assertRaises(subject.CaptureError):
                    session.reset_fixture_soft_mute()
                write.assert_not_called()
                self.assertEqual(session.fixture_recovery_requests, [])

    def test_fixture_reset_unknown_write_result_is_preserved_and_cannot_be_retried(self):
        for outcome in (OSError("lost PTY result"), 0):
            with self.subTest(outcome=outcome):
                session = self.muted_fixture()
                effect = {"side_effect": outcome} if isinstance(outcome, Exception) else {"return_value": outcome}
                with mock.patch.object(subject.os, "write", **effect) as write:
                    with self.assertRaisesRegex(subject.CaptureError, "uncertain") as caught:
                        session.reset_fixture_soft_mute()
                    receipt = caught.exception.fixture_recovery_receipt
                    self.assertEqual(receipt["transport_outcome"], "uncertain")
                    self.assertEqual(receipt["write_attempts"], 1)
                    self.assertEqual(json.loads(Path(receipt["receipt_path"]).read_text()), receipt)
                    with self.assertRaisesRegex(subject.CaptureError, "cannot be retried"):
                        session.reset_fixture_soft_mute()
                    write.assert_called_once_with(session.master_fd, b"m")
                self.assertEqual(session.finish(False)["fixture_recovery_requests"], [receipt])
                self.assertEqual(len(session.control_requests), 1)

    def test_fixture_reset_cannot_write_when_preinput_intent_is_not_durable(self):
        session = self.muted_fixture()
        with mock.patch.object(subject.os, "fsync", side_effect=OSError("sync failed")), \
                mock.patch.object(subject.os, "write") as write:
            with self.assertRaisesRegex(subject.CaptureError, "no input dispatched"):
                session.reset_fixture_soft_mute()
            write.assert_not_called()
        with mock.patch.object(subject.os, "write") as write, self.assertRaisesRegex(subject.CaptureError, "existing intent"):
            session.reset_fixture_soft_mute()
        write.assert_not_called()

    def test_timing_train_has_exact_edges_distinct_pulses_and_no_setting_checkpoints(self):
        source = subject.jbv1_timing_scenario()["samples"]
        groups = [[row for row in source if row["phaseIndex"] == index] for index in range(7)]
        self.assertEqual([group[0]["offsetSeconds"] for group in groups], [0.,600.,600.5,601.5,602.,603.,603.5])
        self.assertEqual([len(group) for group in groups], [1800,2,3,2,3,2,1800])
        self.assertEqual([groups[index][0]["frequencyGHz"] for index in (1,3,5)], [34.7,34.75,34.8])
        self.assertTrue(all(right["offsetSeconds"] > left["offsetSeconds"] for left,right in zip(source,source[1:])))
        self.assertFalse(any("mode" in row or "volume" in row for row in source))

    def test_timing_session_owns_exactly_one_control_and_fixed_train_completion(self):
        session = self.jbv1("jbv1-timing")
        self.assertIn("--hide-after-subscribe", session.process.command)
        with mock.patch.object(subject.os, "write", return_value=1) as write:
            session.release_after_idle(3, timeout_s=1)
            self.jbv1_phase(session, 0)
            session.next_change()
            self.jbv1_phase(session, 1)
            with self.assertRaises(subject.CaptureError):
                session.next_change()
            for index in range(2,7):
                self.jbv1_phase(session,index)
            self.clock.now += 2
            self.jbv1_phase(session,6,sequence=8)
            self.assertEqual([call.args[1] for call in write.call_args_list], [b" ",b"."])
        result = session.finish(True)
        self.assertTrue(result["lifecycle_completed"])
        self.assertTrue(result["fixed_train_completed"])
        self.assertEqual(result["completion_kind"], "fixed_train")
        self.assertFalse(result["authored_timeline_completed"])

    def test_timing_train_cannot_complete_with_missing_phase_or_short_final_clear(self):
        for missing in (None,3):
            session = self.jbv1("jbv1-timing")
            with mock.patch.object(subject.os, "write", return_value=1):
                session.release_after_idle(3, timeout_s=1)
                self.jbv1_phase(session,0)
                session.next_change()
                for index in range(1,7):
                    if index != missing:
                        self.jbv1_phase(session,index)
                if missing is not None:
                    self.clock.now += 2
                    self.jbv1_phase(session,6,sequence=8)
            self.assertFalse(session.finish(True)["lifecycle_completed"])

    def test_handshake_timeout_distinguishes_process_radio_advertising_and_start(self):
        session = self.jbv1()
        session.log_path.write_text("Bluetooth is not powered on for this process.\n")
        session.process.feed({"state": "session_transport", "active": False})
        with mock.patch.object(subject.os, "write") as write:
            with self.assertRaisesRegex(subject.CaptureError, "Bluetooth unavailable"):
                session.release_after_idle(timeout_s=.2)
            session.process.feed({"state": "advertising_state", "advertising": True})
            with self.assertRaisesRegex(subject.CaptureError, "advertising observed, no active display subscription"):
                session.release_after_idle(timeout_s=.2)
            session.process.feed({"state": "session_transport", "active": True})
            with self.assertRaisesRegex(subject.CaptureError, "START missing"):
                session.release_after_idle(timeout_s=.2)
            write.assert_not_called()

    def test_jbv1_readiness_and_failed_control_do_not_claim_transition(self):
        session = self.jbv1()
        session.process.feed({"state": "session_transport", "active": False})
        with mock.patch.object(subject.os, "write", return_value=1) as write:
            with self.assertRaisesRegex(subject.CaptureError, "readiness"):
                session.release_after_idle(3, timeout_s=.2)
            write.assert_not_called()
            session.process.feed({"state": "session_transport", "active": True})
            session.release_after_idle(3, timeout_s=1)
        self.jbv1_phase(session, 0)
        with mock.patch.object(subject.os, "write", return_value=0):
            with self.assertRaisesRegex(subject.CaptureError, "written completely"):
                session.next_change()
        self.assertEqual(session.control_requests, [])
        self.assertFalse(session.finish(True)["lifecycle_completed"])

    def test_canonical_clear_requires_acceptance_exact_payload_channel_checksum_and_time(self):
        self.assertTrue(subject.is_clear_notification(clear_event()))
        for patch in ({"state": "notification_requested"}, {"characteristic": "B8D2"},
                      {"payloadHex": "AAD8EA430800000000000000B8AB"},
                      {"payloadHex": "AAD8EA430811000000000000C8AB"},
                      {"payloadHex": "broken"}, {"hostMonotonicNs": True}):
            with self.subTest(patch=patch):
                self.assertFalse(subject.is_clear_notification({**clear_event(), **patch}))

    def test_private_scenario_is_live_and_leaves_clear_to_existing_player(self):
        scenario = subject.clearance_scenario()
        self.assertEqual(scenario["samples"][-1]["offsetSeconds"], 5)
        self.assertTrue(all(sample["strength"] == 6 for sample in scenario["samples"]))
        replay = self.replay()
        command = replay.process.command
        self.assertIn("--quiet-after-complete", command)
        self.assertNotIn("--exit-on-complete", command)
        self.assertNotIn("--always-alerts", command)
        self.assertNotIn("--no-wait", command)
        self.assertNotIn("--hide-after-subscribe", command)

    def test_persistence_uses_existing_multi_alert_scenario(self):
        replay = self.replay("persistence")
        self.assertIn("--persistence-coverage", replay.process.command)
        self.assertNotIn("--scenario", replay.process.command)

    def test_warning_reuses_owned_paused_transport_with_exact_failed_encounter(self):
        authored = subject.warning_scenario()
        self.assertEqual(len(authored["samples"]), 28)
        self.assertEqual(authored["samples"][-1]["offsetSeconds"], 9)
        session = subject.ReplaySession(self.executable, self.root / "warning", "warning", authored=authored,
            detector_volume=0, lease_factory=lambda: self.lease, process_factory=Process,
            clock=self.clock, sleep=self.clock.sleep)
        self.sessions.append(session)
        session.start()
        command = session.process.command
        self.assertIn("--quiet-after-complete", command)
        self.assertIn("--paused", command)
        self.assertEqual(command[command.index("--volume") + 1], "0,0")
        self.assertEqual(json.loads((session.out_dir / "warning-input.json").read_text()), authored)
        self.assertFalse(session.paused_ready())

    def test_warning_release_requires_seven_idle_seconds_before_the_warning_deadline(self):
        from test_behavior_audio_runner import capture_replies, notification, packet
        for delayed in (False, True):
            with self.subTest(delayed=delayed):
                clock = Clock()
                session = subject.ReplaySession(self.executable, self.root / ("delayed" if delayed else "prompt"),
                    "warning", authored=subject.warning_scenario(), detector_volume=0,
                    lease_factory=Lease, process_factory=Process, clock=clock, sleep=clock.sleep)
                self.sessions.append(session)
                session.start()
                session.process.output.write("paused\nreqStartAlertData — alert table enabled\n".encode())
                raw = packet([0xAA, 0xD8, 0xEA, 0x31, 9, 0x77, 0x77, 0, 0, 0, 0xC, 4, 0])
                session.process.feed({"state": "session_transport", "active": True}, notification(raw, 1_000_000_000, 1),
                                     *capture_replies(0, 1_000_000_000))
                if delayed:
                    clock.now = 8
                with mock.patch.object(subject.os, "write", return_value=1) as write:
                    if delayed:
                        with self.assertRaisesRegex(subject.CaptureError, "pre-warning"):
                            session.release_after_idle(7, timeout_s=1)
                        write.assert_not_called()
                    else:
                        record = session.release_after_idle(7, timeout_s=1)
                        write.assert_called_once()
                        self.assertGreaterEqual(record["release_before_ns"] - record["idle_started_ns"], 7_000_000_000)

    def test_replay_refuses_evidence_under_git_checkout(self):
        (self.root / ".git").write_text("gitdir: nowhere")
        with self.assertRaisesRegex(ValueError, "outside Git"):
            subject.ReplaySession(self.executable, self.root / "nested")

    def test_start_failure_releases_lease_and_pty(self):
        with self.assertRaisesRegex(OSError, "launch refused"):
            self.replay(factory=mock.Mock(side_effect=OSError("launch refused")))
        self.assertTrue(self.lease.closed)
        self.assertIsNone(self.sessions[-1].master_fd)
        self.assertFalse(self.sessions[-1].result["lifecycle_completed"])

    def test_partial_machine_line_waits_for_completion(self):
        replay = self.replay()
        replay.log_handle.write(b'noise\nV1REPLAY_EVENT {"state":"complete"')
        replay.log_handle.flush()
        self.assertEqual(replay.poll(), [])
        replay.log_handle.write(b'}\n')
        replay.log_handle.flush()
        self.assertEqual([row["state"] for row in replay.poll()], ["complete"])
        self.assertEqual(len(replay.poll()), 1)

    def test_malformed_machine_evidence_prevents_lifecycle_pass_and_still_cleans_up(self):
        replay = self.replay()
        replay.log_handle.write(b'V1REPLAY_EVENT {broken}\n')
        replay.log_handle.flush()
        result = replay.finish(True)
        self.assertFalse(result["lifecycle_completed"])
        self.assertIn("malformed", result["errors"][0])
        self.assertTrue(self.lease.closed)
        self.assertEqual(replay.process.stop_count, 1)
        self.assertEqual(replay.finish(True), result)

    def test_complete_deadline_is_bounded_and_pumps_single_usb_owner(self):
        replay = self.replay()
        pump = mock.Mock()
        with self.assertRaisesRegex(subject.CaptureError, "deadline"):
            replay.wait_complete(.2, pump=pump)
        self.assertGreater(pump.call_count, 0)
        self.assertLessEqual(self.clock(), 1.25)

    def test_early_exit_is_not_treated_as_complete(self):
        replay = self.replay()
        replay.process.code = 0
        with self.assertRaisesRegex(subject.CaptureError, "exited early"):
            replay.wait_complete(.2)

    def test_quiet_tail_requires_complete_clear_and_active_transport(self):
        replay = self.replay()
        with self.assertRaisesRegex(subject.CaptureError, "completed playback"):
            replay.hold_quiet(.1)
        replay.process.feed({"state": "complete"})
        with self.assertRaisesRegex(subject.CaptureError, "count-zero"):
            replay.hold_quiet(.1)
        replay.process.feed({"state": "stimulus_requested", "requestedHostMonotonicNs": 900_000_000,
                             "expected": {"phase": "external"}}, clear_event(), idle_event())
        with self.assertRaisesRegex(subject.CaptureError, "active transport"):
            replay.hold_quiet(.1)

    def test_quiet_tail_returns_host_anchor_without_claiming_dut_ack(self):
        replay = self.replay()
        self.ready(replay)
        result = replay.hold_quiet(.2)
        self.assertEqual(result["clear_accepted_ns"], 1_000_000_000)
        self.assertEqual(result["idle_accepted_ns"], 1_010_000_000)
        self.assertEqual(result["quiet_started_ns"], result["idle_accepted_ns"])
        self.assertEqual(result["clear_bundle_skew_ns"], 10_000_000)
        self.assertEqual(result["anchor_kind"], "host_notification_acceptance")
        self.assertGreaterEqual(result["observed_until_ns"], 1_210_000_000)
        final = replay.finish(True)
        self.assertTrue(final["lifecycle_completed"])
        self.assertFalse(final["notification_acceptance_is_dut_ack"])

    def test_scenario_clear_bundle_is_not_mistaken_for_the_terminal_quiet_anchor(self):
        replay = self.replay()
        replay.process.feed({"state": "session_transport", "active": True},
            {"state": "stimulus_requested", "requestedHostMonotonicNs": 900_000_000,
             "sourceIndex": 15, "expected": {"phase": "final_clear"}},
            {**clear_event(), "stimulusSequence": 16}, {"state": "complete"})
        replay.wait_complete(.1)
        calls = 0
        def deliver_pending():
            nonlocal calls
            calls += 1
            if calls == 1:
                replay.process.feed({**idle_event(1_050_000_000), "stimulusSequence": 16})
            if calls == 2:
                replay.process.feed(clear_event(1_100_000_000))
            if calls == 3:
                replay.process.feed(idle_event(1_110_000_000))
        result = replay.hold_quiet(.2, pump=deliver_pending)
        self.assertEqual(result["clear_accepted_ns"], 1_100_000_000)

    def test_terminal_count_zero_without_idle_display_cannot_qualify_silence(self):
        replay = self.replay()
        replay.process.feed({"state": "session_transport", "active": True},
                            {"state": "stimulus_requested", "requestedHostMonotonicNs": 900_000_000},
                            clear_event(), {"state": "complete"})
        with self.assertRaisesRegex(subject.CaptureError, "count-zero/idle-display bundle"):
            replay.hold_quiet(.1, delivery_timeout_s=.1)

    def test_terminal_idle_requires_checksum_zero_leds_resting_glyph_and_untagged_acceptance(self):
        self.assertTrue(subject.is_idle_notification(idle_event()))
        for patch in ({"state": "notification_requested"}, {"characteristic": "B4E0"},
                      {"payloadHex": "AAD8EA310906063F24240C044089AB"},
                      {"payloadHex": "AAD8EA310977770000000C0440E5AB"},
                      {"stimulusSequence": 7}, {"emissionOrdinal": 1}):
            with self.subTest(patch=patch):
                self.assertFalse(subject.is_idle_notification({**idle_event(), **patch}))

    def test_late_idle_bundle_is_incomplete_and_repeated_idle_breaks_silence(self):
        replay = self.replay()
        replay.process.feed({"state": "session_transport", "active": True},
                            {"state": "stimulus_requested", "requestedHostMonotonicNs": 900_000_000},
                            clear_event(), idle_event(1_251_000_000), {"state": "complete"})
        with self.assertRaisesRegex(subject.CaptureError, "0.25 second"):
            replay.hold_quiet(.1)
        replay = self.replay()
        self.ready(replay)
        replay.process.feed(idle_event(1_020_000_000))
        with self.assertRaisesRegex(subject.CaptureError, "later traffic"):
            replay.hold_quiet(.1)

    def test_old_unattributed_clear_does_not_qualify_a_new_run(self):
        events = [clear_event(), {"state": "stimulus_requested",
                                 "requestedHostMonotonicNs": 2_000_000_000}]
        self.assertIsNone(subject.terminal_clear_event(events))

    def test_late_notification_invalidates_quiet_claim(self):
        replay = self.replay()
        self.ready(replay)
        replay.process.feed({**clear_event(1_000_000_001), "payloadHex": "AAD8EA3109"})
        with self.assertRaisesRegex(subject.CaptureError, "later traffic"):
            replay.hold_quiet(.1)

    def test_notification_during_final_tail_sleep_is_not_missed(self):
        replay = self.replay()
        self.ready(replay)
        def sleep_and_deliver(seconds):
            self.clock.sleep(seconds)
            if self.clock() >= 1.11:
                replay.process.feed(idle_event(round(self.clock() * 1e9)))
        replay.sleep = sleep_and_deliver
        with self.assertRaisesRegex(subject.CaptureError, "later traffic"):
            replay.hold_quiet(.1)

    def test_disconnect_and_reconnect_during_tail_cannot_pass_as_connected_quiet(self):
        replay = self.replay()
        self.ready(replay)
        replay.process.feed({"state": "session_transport", "active": False},
                             {"state": "session_transport", "active": True})
        with self.assertRaisesRegex(subject.CaptureError, "lost transport"):
            replay.hold_quiet(.1)

    def test_restart_requires_a_new_complete_event(self):
        replay = self.replay()
        self.ready(replay)
        with mock.patch.object(subject.os, "write") as write:
            replay.restart()
        write.assert_called_once_with(replay.master_fd, b"r")
        with self.assertRaisesRegex(subject.CaptureError, "deadline"):
            replay.wait_complete(.1)
        replay.process.feed({"state": "complete"})
        replay.wait_complete(.1)
        self.assertTrue(replay.finish(True)["lifecycle_completed"])

    def test_phase_intervals_preserve_restart_and_reject_backwards_time(self):
        def event(when, phase, source_index):
            return {"state": "stimulus_requested", "requestedHostMonotonicNs": when,
                    "sourceIndex": source_index, "expected": {"phase": phase}}
        phases = subject.phase_intervals([event(1, "a", 0), event(2, "a", 1),
                                         event(3, "b", 2), event(4, "b", 0)])
        self.assertEqual([(row["start_ns"], row["end_ns"]) for row in phases], [(1, 3), (3, 4), (4, None)])
        with self.assertRaisesRegex(subject.CaptureError, "backwards"):
            subject.phase_intervals([event(4, "a", 0), event(3, "a", 1)])

    def test_camera_preflight_failure_stops_and_never_restarts_camera(self):
        camera = mock.Mock()
        camera.stop.return_value = {"result": "CAPTURE_FAILED"}
        session = subject.CaptureSession(self.root / "camera", camera_factory=lambda *args: camera,
            preflight=lambda _: {"result": "INCONCLUSIVE", "diagnostics": [{
                "message": "camera capture could not start", "measured": {"errors": ["Swift module conflict"]},
            }]})
        with self.assertRaisesRegex(subject.CaptureError, "Swift module conflict"):
            session.start()
        camera.stop.assert_called_once_with(False)
        with self.assertRaisesRegex(subject.CaptureError, "twice"):
            session.start()

    def test_camera_markers_use_monotonic_clock_and_cannot_override_identity(self):
        camera = mock.Mock()
        camera.stop.return_value = {"result": "CAPTURE_FAILED"}
        session = subject.CaptureSession(self.root / "camera", camera_factory=lambda *args: camera,
            preflight=lambda _: {"result": "PASS"}, clock_ns=lambda: 123)
        session.start()
        marker = session.mark("saved", case="palette-a")
        self.assertEqual(marker["host_monotonic_ns"], 123)
        with self.assertRaises(ValueError):
            session.mark("bad", host_monotonic_ns=1)
        session.finish(False)
        with self.assertRaises(subject.CaptureError):
            session.mark("late")
        self.assertEqual(len((session.out_dir / "behavior_markers.ndjson").read_text().splitlines()), 2)

    def test_recorder_stop_calls_recovery_before_slow_video_verification(self):
        camera = camera_capture.CameraCapture(self.root / "camera", 1)
        camera.process = object()
        events = []

        def stopped():
            events.append("recorder_stopped")
            camera.process = None
            camera.recorder_returncode = 0

        def verify():
            events.append("video_verification")
            raise RuntimeError("fixture verification failed after recovery")

        with mock.patch.object(camera, "_stop_process", side_effect=stopped), \
                mock.patch.object(camera, "_verify_video_timing", side_effect=verify):
            with self.assertRaisesRegex(RuntimeError, "after recovery"):
                camera.stop(False, after_recording=lambda: events.append("recovered"))
        self.assertEqual(events, ["recorder_stopped", "recovered", "video_verification"])

    def test_capture_adapter_forwards_recovery_and_handles_already_finished_capture(self):
        camera = mock.Mock()
        events = []

        def stop(completed, *, after_recording=None):
            events.append("stopped")
            after_recording()
            events.append("verified")
            return {"result": "CAPTURE_FAILED"}

        camera.stop.side_effect = stop
        session = subject.CaptureSession(self.root / "camera", camera_factory=lambda *args: camera,
                                        preflight=lambda _: {"result": "PASS"})
        session.start()
        recovered = mock.Mock(side_effect=lambda: events.append("recovered"))
        result = session.finish(False, after_recording=recovered)
        self.assertEqual(events, ["stopped", "recovered", "verified"])
        self.assertEqual(session.finish(False, after_recording=recovered), result)
        self.assertEqual(camera.stop.call_count, 1)
        self.assertEqual(recovered.call_count, 2)  # Coordinator's restore_once owns idempotence.

    def test_media_subprocesses_have_explicit_time_bounds(self):
        camera = camera_capture.CameraCapture(self.root / "camera", 1)
        camera.ffprobe, camera.ffmpeg = "fixture-ffprobe", "fixture-ffmpeg"
        for operation in (camera._probe_video,
                          lambda: camera._decode_profile_frame(self.root / "frame.png"),
                          lambda: camera._extract_video_still(self.root / "movie.mov", self.root / "still.png", 1)):
            with self.subTest(operation=operation), mock.patch.object(camera_capture.subprocess, "run",
                    side_effect=subject.subprocess.TimeoutExpired("fixture", 30)) as run:
                with self.assertRaises(subject.subprocess.TimeoutExpired):
                    operation()
                self.assertEqual(run.call_args.kwargs["timeout"], 30)
        with mock.patch.object(camera_timing.subprocess, "run",
                side_effect=subject.subprocess.TimeoutExpired("fixture", 1200)) as run:
            with self.assertRaises(subject.subprocess.TimeoutExpired):
                camera_timing.probe_all_video_frames("fixture-ffprobe", self.root / "movie.mov")
            self.assertEqual(run.call_args.kwargs["timeout"], 1200)

    def test_full_video_probe_timeout_is_retained_as_failed_evidence(self):
        output = self.root / "timing-result.json"
        records = [
            {"status": "written", "frame_seq": 1},
            {"status": "writer_drop", "frame_seq": 2},
            {"status": "capture_drop", "frame_seq": 3, "timestamp_error": "invalid_source_pts"},
            {"status": "timestamp_error", "frame_seq": 4, "timestamp_error": "invalid_source_pts"},
        ]
        with mock.patch.object(camera_timing, "load_frame_sidecar", return_value=records), \
                mock.patch.object(camera_timing, "probe_all_video_frames",
                    side_effect=subject.subprocess.TimeoutExpired("fixture-ffprobe", 1200)):
            result = camera_timing.verify_video_file("fixture-ffprobe", self.root / "movie.mov",
                                                    self.root / "sidecar.ndjson", output)
        self.assertEqual(result["status"], "probe_error")
        self.assertEqual(result["source_frame_count"], 4)
        self.assertEqual(result["written_frame_count"], 1)
        self.assertEqual(result["encoded_frame_count"], 0)
        self.assertEqual(result["capture_drop_count"], 1)
        self.assertEqual(result["writer_drop_count"], 1)
        self.assertEqual(result["timestamp_error_count"], 2)
        self.assertEqual(result["missing_encoded_frame_count"], 1)
        self.assertEqual(result["missing_encoded_frames"], [{"frame_seq": 1}])
        self.assertEqual(json.loads(output.read_text()), result)

    def test_timing_failures_without_a_sidecar_preserve_the_original_diagnostic(self):
        camera = camera_capture.CameraCapture(self.root, 1)
        for module, operation, status, detail in (
            (camera_timing, "load_frame_sidecar", "sidecar_error", "fixture error"),
            (camera_capture, "verify_video_file", "verification_error", "OSError: fixture error"),
        ):
            with self.subTest(status=status), mock.patch.object(module, operation, side_effect=OSError("fixture error")):
                result = camera._verify_video_timing()
                self.assertEqual(result["status"], status)
                self.assertEqual(result["first_mismatch"], {"type": status, "detail": detail})
                self.assertEqual(result["source_frame_count"], 0)
                self.assertEqual(result["missing_encoded_frames"], [])
                self.assertEqual(json.loads(camera.video_timing_verification_path.read_text()), result)

    def frames(self, *, missing=(), decoder_shift=0):
        # Tests selection against a known verified timeline; constructor's
        # integrity admission is tested separately below.
        frames = subject.RecordedFrames.__new__(subject.RecordedFrames)
        frames.video = self.root / "video.mov"
        frames.host = [1_000_000_000 + index * 5_000_000 for index in range(201) if index not in missing]
        frames.pts = [(value - 1_000_000_000) / 1e9 for value in frames.host]
        frames.decoder = lambda video, when: (when + decoder_shift, "original-rgb")
        return frames

    def test_frame_reader_requires_manifest_before_decoding(self):
        decoder = mock.Mock()
        with self.assertRaises((OSError, RuntimeError)):
            subject.RecordedFrames(self.root, decoder=decoder)
        decoder.assert_not_called()

    def test_frame_selection_returns_actual_row_times_and_bounds_step(self):
        samples = self.frames().decoded_samples(1_100_000_000, 1_700_000_001, .2)
        self.assertEqual(samples[0]["host_monotonic_ns"], 1_100_000_000)
        self.assertEqual(samples[-1]["host_monotonic_ns"], 1_700_000_000)
        self.assertTrue(all(sample["rgb"] == "original-rgb" for sample in samples))
        self.assertTrue(all(b["host_monotonic_ns"] - a["host_monotonic_ns"] <= 200_000_000
                            for a, b in zip(samples, samples[1:])))

    def test_capture_gap_cannot_be_interpolated_into_success(self):
        with self.assertRaisesRegex(subject.CaptureError, "gap"):
            self.frames(missing=range(35, 46)).decoded_samples(1_200_000_000, 1_800_000_000)

    def test_decoder_drift_and_outside_capture_are_rejected(self):
        with self.assertRaisesRegex(subject.CaptureError, "20 ms"):
            self.frames(decoder_shift=.025).decoded_samples(1_200_000_000, 1_800_000_000)
        with self.assertRaisesRegex(subject.CaptureError, "outside"):
            self.frames().decoded_samples(900_000_000, 1_800_000_000)
        with self.assertRaisesRegex(subject.CaptureError, "verified camera timeline"):
            self.frames(decoder_shift=.001).decoded_samples(1_200_000_000, 1_800_000_000)


class DeferredCameraTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def test_release_precedes_file_worker_and_no_worker_calls_camera_controls(self):
        from concurrent.futures import ThreadPoolExecutor
        import threading
        camera = camera_capture.CameraCapture(self.root / "camera", 1)
        camera.out_dir.mkdir()
        camera.process = mock.Mock()
        events = []
        lane = threading.get_ident()
        def stopped():
            self.assertEqual(threading.get_ident(), lane)
            camera.recorder_returncode = 0
            camera.process = None
            events.append("recorder-closed")
        def controls():
            self.assertEqual(threading.get_ident(), lane)
            events.append("hardware-profile")
        def verify():
            self.assertNotEqual(threading.get_ident(), lane)
            events.append("file-verification")
            return {"status": "verified"}
        for name in ("video_path", "frame_timing_path", "video_timing_verification_path", "preflight_path"):
            getattr(camera, name).write_bytes(b"retained")
        with mock.patch.object(camera, "_stop_process", side_effect=stopped), \
                mock.patch.object(camera, "_validate_live_profile", side_effect=controls) as live, \
                mock.patch.object(camera, "_verify_video_timing", side_effect=verify) as video, \
                mock.patch.object(camera, "_probe_video", return_value={"duration_seconds": 2., "width": 1280, "height": 720, "average_frame_rate": 200.}), \
                mock.patch.object(camera, "_validate_recording_profile", return_value={"result": "PASS"}), \
                mock.patch.object(camera, "_extract_video_still", side_effect=lambda video, path, when: path.write_bytes(b"retained")):
            camera.release(after_recording=lambda: events.append("device-restored"))
            self.assertEqual(events, ["recorder-closed", "hardware-profile", "device-restored"])
            with ThreadPoolExecutor(max_workers=1) as pool:
                result = pool.submit(camera.finalize, True).result(timeout=3)
            self.assertEqual(result["result"], "CAPTURED")
            self.assertEqual(camera.stop(True), result)
            live.assert_called_once()
            video.assert_called_once()
        self.assertEqual(events[-1], "file-verification")

    def timing_camera(self):
        camera = camera_capture.CameraCapture(self.root / "camera", 1)
        camera.out_dir.mkdir()
        camera.process = mock.Mock()
        camera.process.poll.return_value = 0
        camera._validate_live_profile = mock.Mock()
        for path in (camera.frame_timing_path, camera.preflight_frame_timing_path):
            path.write_text('{"address":"test@example.invalid","time":123}\n')
        return camera

    def test_sidecar_worker_produces_identical_redaction_before_release(self):
        camera = self.timing_camera()
        raw = camera.frame_timing_path.read_text()
        expected = camera_capture.sanitize_artifact_value(raw, run_dir=camera.out_dir)
        self.assertNotEqual(raw, expected)
        events = []
        launch = camera_capture.subprocess.Popen
        def spawn(*args, **kwargs):
            self.assertIsNone(camera.process)
            camera._validate_live_profile.assert_called_once()
            self.assertEqual(camera.preflight_frame_timing_path.read_text(), expected)
            events.append("spawn")
            return launch(*args, **kwargs)
        with mock.patch.object(camera_capture, "TIMING_WORKER_MIN_BYTES", 1), \
                mock.patch.object(camera_capture.subprocess, "Popen", side_effect=spawn):
            camera.release(after_recording=lambda: events.append("recover"))
        self.assertEqual(events, ["spawn", "recover"])
        self.assertEqual(camera.frame_timing_path.read_text(), expected)

    def test_sidecar_worker_joined_even_when_usb_recovery_raises(self):
        camera = self.timing_camera()
        worker = mock.Mock()
        worker.wait.return_value = worker.poll.return_value = 0
        def recover():
            worker.wait.assert_not_called()
            with self.assertRaisesRegex(RuntimeError, "positively released"):
                camera.finalize(True)
            raise RuntimeError("USB return failed")
        with mock.patch.object(camera_capture, "TIMING_WORKER_MIN_BYTES", 1), \
                mock.patch.object(camera_capture.subprocess, "Popen", return_value=worker):
            with self.assertRaisesRegex(RuntimeError, "USB return failed"):
                camera.release(after_recording=recover)
        worker.wait.assert_called_once_with(timeout=camera_capture.TIMING_WORKER_JOIN_SECONDS)
        with self.assertRaisesRegex(RuntimeError, "positively released"):
            camera.finalize(True)

    def test_sidecar_worker_timeout_reaped_and_never_published(self):
        camera = self.timing_camera()
        worker = mock.Mock()
        worker.wait.side_effect = [camera_capture.subprocess.TimeoutExpired("scrub", 1), -9]
        worker.poll.return_value = None
        recover = mock.Mock()
        with mock.patch.object(camera_capture, "TIMING_WORKER_MIN_BYTES", 1), \
                mock.patch.object(camera_capture.subprocess, "Popen", return_value=worker):
            with self.assertRaisesRegex(RuntimeError, "timed out"):
                camera.release(after_recording=recover)
        worker.kill.assert_called_once()
        self.assertEqual(worker.wait.call_count, 2)
        recover.assert_called_once()
        with self.assertRaisesRegex(RuntimeError, "did not complete"):
            camera.release()
        with self.assertRaisesRegex(RuntimeError, "positively released"):
            camera.finalize(True)

    def test_sidecar_worker_failure_blocks_publication_after_recovery(self):
        camera = self.timing_camera()
        worker = mock.Mock()
        worker.wait.return_value = worker.poll.return_value = 1
        recover = mock.Mock()
        with mock.patch.object(camera_capture, "TIMING_WORKER_MIN_BYTES", 1), \
                mock.patch.object(camera_capture.subprocess, "Popen", return_value=worker):
            with self.assertRaisesRegex(RuntimeError, "privacy check failed"):
                camera.release(after_recording=recover)
        recover.assert_called_once()
        worker.kill.assert_not_called()
        with self.assertRaisesRegex(RuntimeError, "positively released"):
            camera.finalize(True)

    def test_standalone_release_keeps_sanitization_synchronous(self):
        camera = self.timing_camera()
        with mock.patch.object(camera_capture, "TIMING_WORKER_MIN_BYTES", 1), \
                mock.patch.object(camera_capture.subprocess, "Popen") as launch:
            camera.release()
        launch.assert_not_called()
        self.assertIn("<redacted-email>", camera.frame_timing_path.read_text())

    def test_sidecar_launch_error_runs_synchronous_redaction(self):
        camera = self.timing_camera()
        with mock.patch.object(camera_capture, "TIMING_WORKER_MIN_BYTES", 1), \
                mock.patch.object(camera_capture.subprocess, "Popen", side_effect=OSError) as launch:
            camera.release(after_recording=lambda: self.assertIn("<redacted-email>", camera.frame_timing_path.read_text()))
        launch.assert_called_once()

    def test_aborted_recorder_keeps_sidecar_sanitization_synchronous(self):
        camera = self.timing_camera()
        with mock.patch.object(camera_capture, "TIMING_WORKER_MIN_BYTES", 1), \
                mock.patch.object(camera_capture.subprocess, "Popen") as launch, \
                mock.patch.object(camera, "_verify_video_timing"):
            self.assertEqual(camera.abort("preflight")["result"], "CAPTURE_FAILED")
        launch.assert_not_called()
        self.assertIn("<redacted-email>", camera.frame_timing_path.read_text())

    def test_unreaped_recorder_cannot_start_reading_or_redacting_sidecars(self):
        camera = self.timing_camera()
        camera.process.poll.return_value = None
        with mock.patch.object(camera_capture.os, "killpg"), \
                mock.patch.object(camera_capture, "_sanitize_text_artifact") as sanitize, \
                mock.patch.object(camera_capture.subprocess, "Popen") as launch:
            with self.assertRaisesRegex(RuntimeError, "exit is unconfirmed"):
                camera.release(after_recording=mock.Mock())
        sanitize.assert_not_called()
        launch.assert_not_called()

    def test_unconfirmed_process_exit_blocks_deferred_finalization(self):
        camera = camera_capture.CameraCapture(self.root / "camera", 1)
        camera.process = mock.Mock()
        recovered = mock.Mock()
        with mock.patch.object(camera, "_stop_process"), \
                mock.patch.object(camera, "_validate_live_profile") as controls:
            with self.assertRaisesRegex(RuntimeError, "exit is unconfirmed"):
                camera.release(after_recording=recovered)
            recovered.assert_called_once()
            controls.assert_not_called()
            with self.assertRaisesRegex(RuntimeError, "positively released"):
                camera.finalize(True)
            # Losing the process reference after a failed reap must not let a
            # second close attempt claim that no camera was ever started.
            camera.process = None
            with self.assertRaisesRegex(RuntimeError, "exit is unconfirmed"):
                camera.release()

    def test_session_releases_before_queued_work_and_missing_media_never_passes(self):
        from concurrent.futures import ThreadPoolExecutor
        import threading
        camera = mock.Mock()
        started, unblock = threading.Event(), threading.Event()
        def finalize(completed):
            started.set()
            if not unblock.wait(2):
                raise RuntimeError("fixture was not released")
            raise RuntimeError("missing original movie")
        camera.finalize.side_effect = finalize
        session = subject.CaptureSession(self.root / "session", camera_factory=lambda *args: camera)
        with self.assertRaisesRegex(subject.CaptureError, "must be released"):
            session.finalize()
        session.release(True)
        camera.release.assert_called_once()
        self.assertTrue(session._markers.closed)
        with ThreadPoolExecutor(max_workers=1) as pool:
            pending = pool.submit(session.finalize)
            self.assertTrue(started.wait(1))
            self.assertFalse(pending.done())
            self.assertIsNone(session.result)
            self.assertFalse((session.out_dir / "behavior_capture_result.json").exists())
            unblock.set()
            result = pending.result(timeout=2)
        self.assertEqual(result["result"], "CAPTURE_FAILED")
        self.assertEqual(session.finalize(), result)
        camera.finalize.assert_called_once_with(True)
        self.assertIn("missing original movie", result["errors"][0])


class BatchedDecodeTests(unittest.TestCase):
    def result(self, *, count=2, metadata=None):
        if metadata is None:
            metadata = ("[Parsed_showinfo] config in time_base: 1/30000\n"
                        "[Parsed_showinfo] n: 0 pts: 30000 pts_time:1 fmt:rgb24 s:1280x720\n"
                        "[Parsed_showinfo] n: 1 pts: 36000 pts_time:1.2 fmt:rgb24 s:1280x720\n")
        return mock.Mock(stdout=b"\x01" * (count * 1280 * 720 * 3), stderr=metadata.encode())

    def test_batch_preserves_original_rgb_and_absolute_pts(self):
        result = self.result()
        with mock.patch.object(subject.subprocess, "run", return_value=result) as launch:
            decoded = subject.decode_original_frames(Path("original.mov"), [1., 1.2])
        self.assertEqual([pts for pts, _ in decoded], [1., 1.2])
        self.assertTrue(all(rgb.shape == (720, 1280, 3) and (rgb == 1).all() for _, rgb in decoded))
        command = launch.call_args.args[0]
        self.assertIn("-copyts", command)
        self.assertNotIn("-skip_frame", command)
        self.assertEqual(command[command.index("-frames:v") + 1], "2")

    def test_missing_frames_metadata_wrong_size_or_pts_cannot_pass(self):
        metadata = self.result().stderr.decode()
        failures = (
            self.result(count=1),
            self.result(metadata=metadata.splitlines()[0] + "\n"),
            self.result(metadata=metadata.replace("s:1280x720", "s:640x360")),
            self.result(metadata=metadata.replace("pts: 36000", "pts: 38000")),
            self.result(metadata=metadata.replace("n: 1", "n: 0")),
            self.result(metadata=metadata.replace("time_base: 1/30000", "time_base: 1/0")),
            self.result(metadata=metadata + "config in time_base: 1/60000\n"),
        )
        for result in failures:
            with self.subTest(stderr=result.stderr[:100]), \
                    mock.patch.object(subject.subprocess, "run", return_value=result), \
                    self.assertRaises(subject.CaptureError):
                subject.decode_original_frames(Path("original.mov"), [1., 1.2])

    def test_failed_media_process_cannot_return_observations(self):
        with mock.patch.object(subject.subprocess, "run", side_effect=subject.subprocess.TimeoutExpired("ffmpeg", 30)), \
                self.assertRaises(subject.CaptureError):
            subject.decode_original_frames(Path("original.mov"), [1., 1.2])

    def test_default_reader_batches_but_preserves_source_selection_and_checks(self):
        frames = subject.RecordedFrames.__new__(subject.RecordedFrames)
        frames.video = Path("original.mov")
        frames.host = [1_000_000_000 + index * 5_000_000 for index in range(2001)]
        frames.pts = [index * .005 for index in range(2001)]
        frames.decoder = subject.decode_original_frame
        def decode(video, times):
            return [(when, "original-rgb") for when in times]
        with mock.patch.object(subject, "decode_original_frames", side_effect=decode) as batch:
            samples = frames.decoded_samples(1_000_000_000, 7_400_000_000)
        self.assertEqual([len(call.args[1]) for call in batch.call_args_list], [16, 16, 1])
        self.assertEqual(len(samples), 33)
        self.assertEqual(samples[-1]["host_monotonic_ns"], 7_400_000_000)
        with mock.patch.object(subject, "decode_original_frames", return_value=[(.001, "unbound-rgb")] * 16), \
                self.assertRaisesRegex(subject.CaptureError, "verified camera timeline"):
            frames.decoded_samples(1_000_000_000, 4_000_000_000)


class NativePresenceTests(unittest.TestCase):
    """Real pipe decoding must account for every native source frame."""

    def setUp(self):
        import numpy as np
        from read_replay_fields import READER_REFERENCE_CROP
        self.np = np
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.frames = subject.RecordedFrames.__new__(subject.RecordedFrames)
        self.frames.video = self.root / "fixture.mov"
        self.frames.rows = [{"status": "written", "frame_seq": 10 + i,
            "host_capture_ns": 1_000_000_000 + i * 5_000_000,
            "video_pts_value": 2_700_000 + 150 * i, "video_pts_timescale": 30_000,
            "source_pts_value": 30_000_000 + 150 * i, "source_pts_timescale": 30_000}
            for i in range(3)]
        self.frames.host = [row["host_capture_ns"] for row in self.frames.rows]
        self.frames.registration = {"result": "PASS", "transform": {
            "kind": "dynamic_similarity", "crop_fractions": list(READER_REFERENCE_CROP)}}
        # Exact camera-sized RGB fixtures span the established 35 visibility floor.
        self.images = []
        for index, level in enumerate((34, 35, 0)):
            rgb = np.zeros((720, 1280, 3), dtype=np.uint8)
            rgb[230:240, 450:460, 0] = level
            self.images.append(rgb)
            (self.root / f"frame-{index}.rgb").write_bytes(rgb.tobytes())
        self.real_popen = subject.subprocess.Popen
        self.processes = []
        self.commands = []

    def emitter(self, *, pts=None, count=3, short=False, exit_code=0, bad_format=False,
                duplicate_index=False, no_metadata=False):
        pts = [2_700_000 + 150 * i for i in range(count)] if pts is None else pts
        records = []
        for i, value in enumerate(pts):
            records.append({"index": 0 if duplicate_index else i, "pts": value,
                            "file": str(self.root / f"frame-{i % 3}.rgb")})
        code = """
import json,sys
from pathlib import Path
records=json.loads(sys.argv[1])
sys.stderr.write('config in time_base: 1/30000, frame_rate: 200/1\\n');sys.stderr.flush()
for record in records:
    if not int(sys.argv[5]):
        sys.stderr.write(f'n: {record["index"]} pts: {record["pts"]} pts_time: 90 fmt:{sys.argv[4]} s:1280x720\\n');sys.stderr.flush()
    raw=Path(record['file']).read_bytes()
    sys.stdout.buffer.write(raw[:-1] if int(sys.argv[2]) else raw);sys.stdout.buffer.flush()
sys.exit(int(sys.argv[3]))
"""
        def launch(command, **kwargs):
            self.commands.append(command)
            process = self.real_popen([sys.executable, "-c", code, json.dumps(records),
                str(int(short)), str(exit_code), "yuv420p" if bad_format else "rgb24",
                str(int(no_metadata))], **kwargs)
            self.processes.append(process)
            return process
        return launch

    def decode(self, **kwargs):
        with mock.patch.object(subject.subprocess, "Popen", side_effect=self.emitter(**kwargs)):
            return self.frames.warning_presence(self.frames.host[0], self.frames.host[-1])

    def test_stream_retains_every_exact_source_identity_and_same_registered_center(self):
        from read_replay_fields import registered_pixels
        rows = self.decode()
        self.assertEqual([row["frame_seq"] for row in rows], [10, 11, 12])
        self.assertEqual([row["host_monotonic_ns"] for row in rows], self.frames.host)
        self.assertEqual([row["source_frame"] for row in rows], self.frames.rows)
        expected = [int((registered_pixels(image, self.frames.registration)[230:375, 450:880]
                         .max(axis=2) >= 35).sum()) for image in self.images]
        self.assertEqual(expected, [0, 100, 0])
        self.assertEqual([row["center_lit_pixels"] for row in rows], expected)
        self.assertEqual([row["video_pts_seconds"] for row in rows], [90, 90.005, 90.01])
        self.assertIn("-copyts", self.commands[0])
        self.assertIn("passthrough", self.commands[0])
        self.assertNotIn("-r", self.commands[0])
        self.assertTrue(all(process.poll() is not None for process in self.processes))
        # A registration change moves the marker out of the observed center.
        self.frames.registration["transform"]["crop_fractions"][0] += 20 / 1280
        shifted = self.decode()
        self.assertEqual([row["center_lit_pixels"] for row in shifted], [0, 0, 0])

    def test_shared_native_observer_retains_exact_frames_and_exposes_retained_gaps(self):
        self.frames.rows[1]["frame_seq"] = 12
        self.frames.rows[2]["frame_seq"] = 13
        observer = lambda rgb, registration: {"observed_peak": int(rgb.max())}
        with mock.patch.object(subject.subprocess, "Popen", side_effect=self.emitter()):
            rows = self.frames.native_observations(self.frames.host[0], self.frames.host[-1],
                                                   observer, allow_missing=True)
        self.assertEqual([row["frame_seq"] for row in rows], [10, 12, 13])
        self.assertEqual([row["observed_peak"] for row in rows], [34, 35, 0])
        self.assertEqual([row["source_frame"] for row in rows], self.frames.rows)
        with mock.patch.object(subject.subprocess, "Popen") as launch:
            with self.assertRaisesRegex(subject.CaptureError, "missing source"):
                self.frames.warning_presence(self.frames.host[0], self.frames.host[-1])
            launch.assert_not_called()

    def test_native_observer_cannot_replace_source_identity(self):
        with mock.patch.object(subject.subprocess, "Popen", side_effect=self.emitter()):
            with self.assertRaisesRegex(subject.CaptureError, "changed source frame identity"):
                self.frames.native_observations(self.frames.host[0], self.frames.host[-1],
                    lambda rgb, registration: {"frame_seq": 99})
        self.assertTrue(all(process.poll() is not None for process in self.processes))

    def test_selected_png_witness_matches_exact_original_rgb_and_retains_hash(self):
        from PIL import Image
        output=self.root.resolve()/"witness.png"
        with mock.patch.object(subject.subprocess,"Popen",side_effect=self.emitter()):
            rows=self.frames.native_observations(self.frames.host[0],self.frames.host[-1],
                lambda rgb,registration:{"peak":int(rgb.max())},frame_outputs={11:output})
        saved=rows[1]["saved_frame"]
        self.np.testing.assert_array_equal(self.np.asarray(Image.open(output)),self.images[1])
        self.assertEqual(saved["sha256"],hashlib.sha256(output.read_bytes()).hexdigest())
        self.assertEqual(saved["size_bytes"],output.stat().st_size)
        self.assertEqual(output.stat().st_mode&0o077,0)
        self.assertNotIn("saved_frame",rows[0])
        self.assertEqual(rows[1]["frame_seq"],11)
        self.assertEqual(rows[1]["source_frame"],self.frames.rows[1])

    def test_unverified_native_stream_cannot_publish_png_witness(self):
        output=self.root.resolve()/"unverified.png"
        with mock.patch.object(subject.subprocess,"Popen",side_effect=self.emitter(pts=[2_700_000,2_700_150,2_700_301])):
            with self.assertRaisesRegex(subject.CaptureError,"decoded PTS"):
                self.frames.native_observations(self.frames.host[0],self.frames.host[-1],
                    lambda rgb,registration:{},frame_outputs={11:output})
        self.assertFalse(output.exists())
        with mock.patch.object(subject.subprocess,"Popen") as launch:
            with self.assertRaisesRegex(ValueError,"twelve selected source"):
                self.frames.native_observations(self.frames.host[0],self.frames.host[-1],
                    lambda rgb,registration:{},frame_outputs={999:output})
            launch.assert_not_called()

    def test_one_tick_wrong_duplicate_or_reordered_pts_cannot_pass(self):
        for pts in ([2_700_001, 2_700_150, 2_700_300],
                    [2_700_000, 2_700_000, 2_700_300],
                    [2_700_000, 2_700_300, 2_700_150]):
            with self.subTest(pts=pts), self.assertRaisesRegex(subject.CaptureError, "decoded PTS"):
                self.decode(pts=pts)

    def test_missing_extra_partial_and_failed_decoder_cannot_pass(self):
        for options in ({"count": 2}, {"count": 4}, {"short": True}, {"exit_code": 1},
                        {"bad_format": True}, {"duplicate_index": True}, {"no_metadata": True}):
            with self.subTest(options=options), self.assertRaises(subject.CaptureError):
                self.decode(**options)
        self.assertTrue(all(process.poll() is not None for process in self.processes))

    def test_source_sequence_hole_and_long_gap_reject_before_decode(self):
        for change in ("sequence", "time"):
            rows = deepcopy(self.frames.rows)
            if change == "sequence":
                rows[1]["frame_seq"] += 1
            else:
                rows[1]["host_capture_ns"] = rows[0]["host_capture_ns"] + 11_000_000
            self.frames.rows = rows
            with mock.patch.object(subject.subprocess, "Popen") as launch:
                with self.subTest(change=change), self.assertRaisesRegex(subject.CaptureError, "missing source"):
                    self.frames.warning_presence(self.frames.host[0], self.frames.host[-1])
                launch.assert_not_called()
            self.frames.rows = [{**row, "frame_seq": 10 + i,
                                "host_capture_ns": 1_000_000_000 + i * 5_000_000}
                               for i, row in enumerate(rows)]

    def test_outside_or_unbounded_window_rejects_before_decode(self):
        for bounds in ((0, 1_010_000_000), (1_000_000_000, 14_000_000_000),
                       (True, 1_010_000_000), (1_000_000_000, 1_000_000_000)):
            with mock.patch.object(subject.subprocess, "Popen") as launch:
                with self.subTest(bounds=bounds), self.assertRaises((ValueError, subject.CaptureError)):
                    self.frames.warning_presence(*bounds)
                launch.assert_not_called()

    def test_deadline_stops_and_reaps_decoder(self):
        with mock.patch.object(subject.time, "monotonic", side_effect=[0., 121., 241.]):
            with self.assertRaisesRegex(subject.CaptureError, "240 seconds"):
                self.decode()
        self.assertEqual(len(self.processes), 1)
        self.assertIsNotNone(self.processes[0].poll())


if __name__ == "__main__":
    unittest.main()
