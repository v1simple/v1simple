#!/usr/bin/env python3
"""Host protocol adversity and exact profile-preservation regressions."""
from copy import deepcopy
import json
import os
from pathlib import Path
import struct
from types import SimpleNamespace
import sys
import tempfile
import unittest
from unittest.mock import patch

import usb_profiles as usb


PROFILE_FIXTURES = Path(__file__).resolve().parents[1] / "test/fixtures/usb_profiles"


def bundle():
    return {"format": "v1simple-profiles", "version": 1, "autoPushEnabled": True,
        "activeSlot": 1, "slots": [
            {"name": name, "profile": "Road", "mode": index, "color": 100 + index,
             "volumeConfigured": index != 0, "volume": index, "muteVolume": 0,
             "darkMode": index == 2, "muteToZero": True, "alertPersist": index,
             "priorityArrowOnly": index == 1}
            for index, name in enumerate(("DEFAULT", "HIGHWAY", "CITY"))],
        "profiles": [{"name": name, "description": "A private fixture description",
            "rawBytes": [1, 17, 33, 65, 129, 255], "displayOn": True,
            "mainVolume": 0, "mutedVolume": 255} for name in ("Road", "Spare")]}


def bundle_v3(definition_count=64, description="Schema three fixture"):
    definitions = [{"index": index,
                    "lowerMHz": 24000 + index if index % 2 == 0 else 0,
                    "upperMHz": 24100 + index if index % 2 == 0 else 0}
                   for index in range(definition_count)]
    detector = {"userSettings": "value", "mode": {"policy": "value", "value": 2},
                "display": "off",
                "volume": {"policy": "temporary", "main": 7, "muted": 2,
                           "feedback": "changed_only", "disconnect": "keep_current"},
                "bluetoothLed": "on",
                "customFrequencies": {"policy": "value", "definitions": definitions}}
    return {"format": "v1simple-profiles", "version": 3, "autoPushEnabled": True,
            "activeSlot": 1,
            "slots": [{"name": name, "profile": "Road", "color": 100 + index,
                       "alertPersist": index, "priorityArrowOnly": index == 1}
                      for index, name in enumerate(("DEFAULT", "HIGHWAY", "CITY"))],
            "profiles": [{"schemaVersion": 3, "name": "Road", "description": description,
                          "rawBytes": [1, 17, 33, 65, 129, 255], "detector": detector}]}


def bundle_v4():
    document = bundle_v3()
    document["version"] = 4
    for slot in document["slots"]:
        slot.update(volumeOverride=False, volume=255, muteVolume=255,
                    darkModeOverride=False, darkMode=False)
    document["slots"][1].update(volumeOverride=True, volume=6, muteVolume=2,
                                 darkModeOverride=True, darkMode=True)
    document["slots"][2].update(volumeOverride=True, volume=0, muteVolume=0,
                                 darkModeOverride=True, darkMode=False)
    return document


class Clock:
    def __init__(self):
        self.now = 0.0

    def __call__(self):
        return self.now

    def sleep(self, duration):
        self.now += duration


class WireDevice:
    """Byte-level peer with an independent catalog and interrupted replies."""
    def __init__(self, clock):
        self.clock = clock
        self.current = bundle()
        self.mode = "normal"
        self.boot = 10
        self.input = bytearray()
        self.output = bytearray()
        self.history = []
        self.cached = None
        self.commits = 0
        self.drop_once = set()
        self.drop_always = set()
        self.drop_request_once = set()
        self.torn_once = set()
        self.bad_crc = False
        self.no_transition = False
        self.mode_rejections = []
        self.backup_rejections = []
        self.extra_after_commit = False
        self.wrong_normal_consumer = False
        self.read_count = 0
        self.upload = bytearray()
        self.closes = 0
        self.write_error_once = False

    def close(self):
        self.closes += 1

    def read(self, count):
        self.read_count += 1
        size = min(count, (1, 7, 3, 31, 11)[self.read_count % 5])
        self.clock.now += .001 if self.output else .01
        result = bytes(self.output[:size])
        del self.output[:size]
        return result

    def write(self, data):
        if self.write_error_once:
            self.write_error_once = False
            raise OSError("simulated USB link loss")
        # Exercise partial host writes independently of fragmented replies.
        consumed = min(23, len(data))
        self.input.extend(data[:consumed])
        self.clock.now += .0001
        while b"\n" in self.input:
            line, _, rest = self.input.partition(b"\n")
            self.input = bytearray(rest)
            if not line:
                continue
            parts = line.decode("ascii").split()
            assert parts[0] == "@V1USB1"
            request_id, verb, args = int(parts[1]), parts[2], parts[3:]
            self.history.append((request_id, verb, args))
            if verb in self.drop_request_once:
                self.drop_request_once.remove(verb)
                continue
            if self.cached and self.cached[0] == request_id:
                assert self.cached[1] == bytes(line), "retry changed its request"
                reply = self.cached[2]
            else:
                reply = self.dispatch(verb, args)
                self.cached = (request_id, bytes(line), reply)
            if verb in self.drop_always:
                continue
            if verb in self.drop_once:
                self.drop_once.remove(verb)
                continue
            frame = b"\n@V1USB1 " + str(request_id).encode() + b" " + json.dumps(reply, separators=(",", ":")).encode() + b"\n"
            if verb in self.torn_once:
                self.torn_once.remove(verb)
                frame = frame[:35] + b"ordinary log interleaved\n"
            self.output.extend(b"unrelated partial log\n" + frame)
        return consumed

    def dispatch(self, verb, args):
        if verb == "status":
            persist = self.current["slots"][self.current["activeSlot"]]["alertPersist"]
            return {"ok": True, "mode": self.mode, "boot": self.boot,
                "git": "1234567", "image": "abcdef123", "slot": self.current["activeSlot"],
                "persist": (persist + 1) % 6 if self.wrong_normal_consumer and self.commits and self.mode == "normal" else persist,
                "enabled": self.current["autoPushEnabled"], "busy": False}
        if verb == "operator-maintenance":
            verb = "maintenance"
        if verb in ("maintenance", "normal"):
            if self.mode == verb:
                return {"ok": True, "mode": verb}
            if self.mode_rejections:
                return {"ok": False, "error": self.mode_rejections.pop(0)}
            if not self.no_transition:
                self.mode = verb
                self.boot += 1
            return {"ok": True, "mode": "restarting"}
        assert self.mode == "maintenance"
        if verb == "backup":
            if self.backup_rejections:
                return self.backup_rejections.pop(0)
            exported = deepcopy(self.current)
            exported["profiles"].reverse()  # Catalog order is not storage meaning.
            self.download = json.dumps(exported, separators=(",", ":")).encode()
            return {"ok": True, "bytes": len(self.download),
                    "crc32": "00000000" if self.bad_crc else usb.crc32(self.download).upper()}
        if verb == "read":
            offset = int(args[0])
            return {"ok": True, "offset": offset, "data": self.download[offset:offset + 64].hex()}
        if verb == "begin":
            self.upload = bytearray()
            self.length, self.checksum = int(args[0]), args[1]
            return {"ok": True, "offset": 0}
        if verb == "write":
            assert int(args[0]) == len(self.upload)
            self.upload.extend(bytes.fromhex(args[1]))
            return {"ok": True, "offset": len(self.upload)}
        if verb == "commit":
            assert len(self.upload) == self.length and usb.crc32(self.upload) == self.checksum
            self.current = json.loads(self.upload)
            self.commits += 1
            count = len(self.current["profiles"])
            if self.extra_after_commit:
                extra = deepcopy(self.current["profiles"][0])
                extra["name"] = "Unexpected"
                self.current["profiles"].append(extra)
            return {"ok": True, "stored": True, "backup_pending": True,
                    "migration_pending": False, "profiles": count}
        if verb == "abort":
            self.upload.clear()
            return {"ok": True}
        raise AssertionError(verb)


class StartingWireDevice(WireDevice):
    """Drop commands received before setup completes on the same open link."""
    def __init__(self, clock, ready_at=6.2):
        super().__init__(clock)
        self.ready_at = ready_at
        self.startup_requests = []

    def write(self, data):
        if self.clock() < self.ready_at:
            self.startup_requests.append((self.clock(), bytes(data)))
            return len(data)
        return super().write(data)


class USBProfilesTests(unittest.TestCase):
    def setUp(self):
        self.clock = Clock()
        self.peer = WireDevice(self.clock)
        self.client = usb.Client(self.peer, timeout=.5, attempts=3, clock=self.clock, sleep=self.clock.sleep)
        self.device = usb.Device(self.client, mode_timeout=.3)
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name)

    def args(self, command, **kwargs):
        return SimpleNamespace(command=command, stay_maintenance=False, backup_before=None, **kwargs)

    def test_fragmented_torn_log_interleaved_reply_retries_exact_request(self):
        self.peer.torn_once.add("status")
        self.peer.output.extend(b"x" * 600 + b"\n@V1USB1 0 {\"ok\":true}\n")
        status = self.device.status()
        self.assertEqual(status["mode"], "normal")
        self.assertEqual(len(self.peer.history), 2)
        self.assertEqual(self.peer.history[0], self.peer.history[1])

    def test_only_explicit_maintenance_uses_operator_entry_on_capable_firmware(self):
        dispatch = self.peer.dispatch

        def capable(verb, args):
            reply = dispatch(verb, args)
            if verb == "status":
                reply["operatorEntry"] = True
            return reply

        self.peer.dispatch = capable
        usb.perform(self.args("maintenance"), self.device)
        self.assertIn("operator-maintenance", [verb for _, verb, _ in self.peer.history])
        self.device.mode("normal")
        self.peer.history.clear()
        with self.device.maintenance():
            pass
        verbs = [verb for _, verb, _ in self.peer.history]
        self.assertIn("maintenance", verbs)
        self.assertNotIn("operator-maintenance", verbs)
        self.peer.dispatch = dispatch
        self.peer.history.clear()
        usb.perform(self.args("maintenance"), self.device)
        self.assertIn("maintenance", [verb for _, verb, _ in self.peer.history])

    def test_parked_runtime_is_visible_and_cannot_confirm_normal(self):
        original = self.peer.dispatch
        def parked(verb, args):
            reply = original(verb, args)
            if verb == "status":
                reply["driveReady"] = False
            return reply
        self.peer.dispatch = parked
        self.assertFalse(self.device.status()["driveReady"])
        with self.assertRaisesRegex(usb.ProfileError, "Drive is unavailable"):
            usb.perform(self.args("normal"), self.device)
        self.peer.mode = "maintenance"
        with self.assertRaisesRegex(usb.TransportError, "new boot"):
            self.device.mode("normal")

    def test_crc_failure_never_creates_backup_and_returns_normal(self):
        self.peer.bad_crc = True
        destination = self.directory / "backup.json"
        with self.assertRaisesRegex(usb.ProfileError, "CRC32"):
            usb.perform(self.args("backup", file=destination), self.device)
        self.assertFalse(destination.exists())
        self.assertEqual(self.peer.mode, "normal")
        self.assertEqual(self.peer.commits, 0)

    def test_catalog_over_supported_limit_is_rejected_before_transport(self):
        oversized = bundle_v3()
        template = oversized["profiles"][0]
        oversized["profiles"] = []
        for index in range(usb.MAX_PROFILE_COUNT + 1):
            profile = deepcopy(template)
            profile["name"] = f"Profile {index + 1}"
            oversized["profiles"].append(profile)
        for slot in oversized["slots"]:
            slot["profile"] = oversized["profiles"][0]["name"]

        with self.assertRaisesRegex(usb.ProfileError, "at most 10 profiles"):
            usb.validate_bundle(oversized)
        self.assertEqual(self.peer.commits, 0)

    def test_legacy_catalog_whose_slot_variants_expand_over_limit_is_rejected_before_transport(self):
        document = bundle()
        template = document["profiles"][0]
        document["profiles"] = []
        for index in range(usb.MAX_PROFILE_COUNT):
            profile = deepcopy(template)
            profile["name"] = f"Profile {index + 1}"
            document["profiles"].append(profile)
        document["slots"][0].update(profile="Profile 1", mode=1, darkMode=False)
        document["slots"][1].update(profile="Profile 1", mode=2, darkMode=True)
        document["slots"][2].update(profile="Profile 2", mode=0, darkMode=False)
        destination = self.directory / "legacy-expands-over-cap.json"
        destination.write_bytes(json.dumps(document).encode())

        with self.assertRaisesRegex(usb.ProfileError, "at most 10 profiles"):
            usb.perform(self.args("restore", file=destination), self.device, announce=lambda _: None)
        self.assertEqual(self.peer.mode, "normal")
        self.assertEqual(self.peer.commits, 0)
        self.assertEqual(self.peer.history, [])

    def test_lost_mode_ack_still_requires_observed_mode_and_new_boot(self):
        self.device.mode_timeout = 2
        self.peer.drop_always.add("maintenance")
        status = self.device.mode("maintenance")
        self.assertEqual((status["mode"], status["boot"]), ("maintenance", 11))
        requests = [request_id for request_id, verb, _ in self.peer.history if verb == "maintenance"]
        self.assertEqual(len(requests), 3)
        self.assertEqual(len(set(requests)), 1)
        self.peer.no_transition = True
        with self.assertRaisesRegex(usb.TransportError, "new boot"):
            self.device.mode("normal")
        self.assertEqual(sum(verb == "normal" for _, verb, _ in self.peer.history), 1)

    def test_lost_mode_request_retries_same_id_before_observing_reboot(self):
        self.peer.drop_request_once.add("maintenance")
        self.device.mode_timeout = 2
        self.client.timeout = .2
        status = self.device.mode("maintenance")
        self.assertEqual((status["mode"], status["boot"]), ("maintenance", 11))
        requests = [request_id for request_id, verb, _ in self.peer.history if verb == "maintenance"]
        self.assertEqual(len(requests), 2)
        self.assertEqual(len(set(requests)), 1)
        self.assertEqual(self.peer.closes, 0)

    def test_busy_mode_requests_retry_with_fresh_ids_in_both_directions(self):
        self.device.mode_timeout = 2
        for target, expected_boot in (("maintenance", 11), ("normal", 12)):
            with self.subTest(target=target):
                self.peer.mode_rejections = ["busy", "busy"]
                status = self.device.mode(target)
                self.assertEqual((status["mode"], status["boot"]), (target, expected_boot))
                requests = [request_id for request_id, verb, _ in self.peer.history if verb == target]
                self.assertEqual(len(requests), 3)
                self.assertEqual(len(set(requests)), 3)
        self.assertEqual(self.peer.commits, 0)
        self.assertEqual(self.peer.closes, 0)

    def test_persistent_busy_stops_at_mode_deadline_without_transition(self):
        original = self.device.status()
        self.peer.mode_rejections = ["busy"] * 20
        self.device.mode_timeout = .6
        started = self.clock()
        with self.assertRaisesRegex(usb.TransportError, "remained busy"):
            self.device.mode("maintenance", original)
        self.assertGreaterEqual(self.clock() - started, .6)
        self.assertLess(self.clock() - started, .61)
        requests = [request_id for request_id, verb, _ in self.peer.history if verb == "maintenance"]
        self.assertGreater(len(requests), 1)
        self.assertEqual(len(set(requests)), len(requests))
        self.assertEqual((self.peer.mode, self.peer.boot, self.peer.commits), ("normal", 10, 0))

    def test_non_busy_mode_rejection_is_not_retried(self):
        self.peer.mode_rejections = ["storage_failed"]
        with self.assertRaisesRegex(usb.DeviceError, "Device rejected the command: storage_failed"):
            self.device.mode("maintenance")
        self.assertEqual(sum(verb == "maintenance" for _, verb, _ in self.peer.history), 1)
        self.assertEqual((self.peer.mode, self.peer.boot), ("normal", 10))

    def test_mode_ack_and_reboot_observation_share_one_deadline(self):
        original = self.device.status()
        self.peer.drop_always.add("status")
        started = self.clock()
        with self.assertRaisesRegex(usb.TransportError, "new boot"):
            self.device.mode("maintenance", original)
        self.assertGreaterEqual(self.clock() - started, self.device.mode_timeout)
        self.assertLess(self.clock() - started, self.device.mode_timeout + .01)
        self.assertEqual(sum(verb == "maintenance" for _, verb, _ in self.peer.history), 1)

    def test_restart_accepts_delayed_reply_to_current_status_id_only(self):
        class QueuedRestart(WireDevice):
            def __init__(self, clock):
                super().__init__(clock)
                self.old_mode_sent = False
                self.delayed = bytearray()
                self.released = False
                self.queued_count = 0

            def dispatch(self, verb, args):
                reply = super().dispatch(verb, args)
                if verb == "status" and self.mode == "maintenance" and not self.old_mode_sent:
                    return {**reply, "mode": "normal", "boot": 10}
                return reply

            def write(self, data):
                before_output, before_requests = len(self.output), len(self.history)
                consumed = super().write(data)
                if (len(self.history) > before_requests and self.history[-1][1] == "status"
                        and self.mode == "maintenance"):
                    if not self.old_mode_sent:
                        self.old_mode_sent = True
                    else:
                        if self.clock() < 8:
                            self.delayed.extend(self.output[before_output:])
                            self.queued_count += 1
                        del self.output[before_output:]
                return consumed

            def read(self, count):
                if not self.released and self.clock() >= 20.5:
                    # This positive reply is for no request from this host.
                    foreign = {**super().dispatch("status", []), "boot": 99}
                    self.output.extend(b"@V1USB1 0 " + json.dumps(foreign).encode() + b"\n")
                    self.output.extend(self.delayed)
                    self.released = True
                return super().read(count)

        peer = QueuedRestart(self.clock)
        device = usb.Device(usb.Client(peer, clock=self.clock, sleep=self.clock.sleep))
        original = device.status()
        status = device.mode("maintenance", original)
        self.assertEqual((status["mode"], status["boot"]), ("maintenance", 11))
        self.assertGreaterEqual(self.clock(), 20.5)
        self.assertLess(self.clock(), 21)
        self.assertGreaterEqual(peer.queued_count, 2)
        self.assertEqual(sum(verb == "maintenance" for _, verb, _ in peer.history), 1)
        answered_old_mode, *awaited_reboot = [rid for rid, verb, _ in peer.history[1:] if verb == "status"]
        self.assertNotIn(answered_old_mode, awaited_reboot)
        self.assertEqual(len(set(awaited_reboot)), 1)

    def test_slow_restart_keeps_complete_status_requests_in_hwcdc_queue(self):
        class SlowRestart(WireDevice):
            def __init__(self, clock):
                super().__init__(clock)
                self.queued = bytearray()
                self.dropped = 0
                self.drained = False

            def write(self, data):
                if self.boot == 11 and not self.drained:
                    # USB accepts the transfer even if the RX queue drops its tail.
                    accepted = min(len(data), 256 - len(self.queued))
                    self.queued.extend(data[:accepted])
                    self.dropped += len(data) - accepted
                    return len(data)
                return super().write(data)

            def read(self, count):
                if not self.drained and self.clock() >= 43.5:
                    self.drained = True
                    pending = self.queued
                    while pending:
                        pending = pending[super().write(pending):]
                return super().read(count)

        for status_id in (123456789, 1234567890):
            with self.subTest(status_id=status_id):
                clock = Clock()
                peer = SlowRestart(clock)
                peer.mode = "maintenance"
                client = usb.Client(peer, clock=clock, sleep=clock.sleep)
                client.next_id = status_id - 2  # Initial status, normal, then reboot status.
                device = usb.Device(client)
                status = device.mode("normal")
                self.assertEqual((status["mode"], status["boot"]), ("normal", 11))
                self.assertGreaterEqual(clock(), 43.5)
                self.assertLess(clock(), 44)  # Consume the first reply without a retry delay.
                self.assertEqual(peer.dropped, 0)
                self.assertEqual(peer.queued, f"\n@V1USB1 {status_id} status\n".encode() * 8)
                self.assertEqual([verb for _, verb, _ in peer.history if verb != "status"], ["normal"])
                self.assertEqual(device.status(), status)

    def test_transport_retries_do_not_extend_mode_deadline(self):
        original = self.device.status()
        self.peer.no_transition = True
        self.peer.drop_always.add("maintenance")
        self.device.mode_timeout = .6
        started = self.clock()
        with self.assertRaisesRegex(usb.TransportError, "new boot"):
            self.device.mode("maintenance", original)
        self.assertGreaterEqual(self.clock() - started, .6)
        self.assertLess(self.clock() - started, .61)
        requests = [request_id for request_id, verb, _ in self.peer.history if verb == "maintenance"]
        self.assertEqual(len(requests), 2)
        self.assertEqual(len(set(requests)), 1)
        self.assertEqual((self.peer.mode, self.peer.boot), ("normal", 10))

    def test_requested_mode_without_new_boot_is_not_confirmed(self):
        dispatch = self.peer.dispatch

        def same_boot(verb, args):
            reply = dispatch(verb, args)
            if verb == "maintenance":
                self.peer.boot = 10
            return reply

        with patch.object(self.peer, "dispatch", side_effect=same_boot):
            with self.assertRaisesRegex(usb.TransportError, "new boot"):
                self.device.mode("maintenance")
        self.assertEqual((self.peer.mode, self.peer.boot), ("maintenance", 10))

    def test_requested_mode_with_different_firmware_is_not_confirmed(self):
        dispatch = self.peer.dispatch

        def changed_image(verb, args):
            reply = dispatch(verb, args)
            if verb == "status" and self.peer.mode == "maintenance":
                reply["image"] = "123abcdef"
            return reply

        with patch.object(self.peer, "dispatch", side_effect=changed_image):
            with self.assertRaisesRegex(usb.ProfileError, "Firmware identity changed"):
                self.device.mode("maintenance")

    def test_successful_mode_transition_keeps_live_link_for_status_and_next_command(self):
        status = self.device.mode("maintenance")
        self.assertEqual((status["mode"], status["boot"]), ("maintenance", 11))
        self.assertEqual(self.peer.closes, 0)
        raw, exported = self.device.backup()
        self.assertTrue(raw)
        self.assertTrue(usb.same_bundle(exported, self.peer.current))
        self.assertEqual(self.peer.closes, 0)

    def test_backup_retries_explicit_storage_busy_without_repeating_commit(self):
        self.peer.mode = "maintenance"
        self.peer.backup_rejections = [
            {"ok": False, "error": "backup_failed", "detail": "Profile storage busy"}
        ] * 2
        desired = usb.migrate_bundle(bundle_v4())
        result = self.device.replace(desired)

        self.assertTrue(result["readback_verified"])
        self.assertTrue(usb.same_bundle(self.peer.current, desired))
        self.assertEqual((self.peer.mode, self.peer.boot, self.peer.commits), ("maintenance", 10, 1))
        requests = [request_id for request_id, verb, _ in self.peer.history if verb == "backup"]
        self.assertEqual(len(requests), 3)
        self.assertEqual(len(set(requests)), 3)
        self.assertEqual(sum(verb == "begin" for _, verb, _ in self.peer.history), 1)
        self.assertEqual(sum(verb == "commit" for _, verb, _ in self.peer.history), 1)
        writes = [args[0] for _, verb, args in self.peer.history if verb == "write"]
        self.assertEqual(len(writes), len(set(writes)))
        self.assertFalse(any(verb in ("maintenance", "normal", "abort") for _, verb, _ in self.peer.history))
        self.assertEqual(self.peer.closes, 0)

    def test_backup_permanent_storage_busy_stops_at_retry_deadline(self):
        self.peer.mode = "maintenance"
        self.peer.backup_rejections = [
            {"ok": False, "error": "backup_failed", "detail": "Profile storage busy"}
        ] * 200
        started = self.clock()
        with self.assertRaisesRegex(usb.TransportError, "storage remained busy"):
            self.device.backup()

        # One short explicit rejection precedes the shared 30-second retry window.
        self.assertGreaterEqual(self.clock() - started, 30)
        self.assertLess(self.clock() - started, 30.1)
        requests = [request_id for request_id, verb, _ in self.peer.history if verb == "backup"]
        self.assertGreater(len(requests), 1)
        self.assertEqual(len(set(requests)), len(requests))
        self.assertTrue(all(verb == "backup" for _, verb, _ in self.peer.history))
        self.assertEqual((self.peer.boot, self.peer.commits), (10, 0))

    def test_backup_other_rejections_fail_immediately_without_exposing_detail(self):
        self.peer.mode = "maintenance"
        for error, detail in (
            ("backup_failed", "Private fixture storage failure"),
            ("backup_failed", None),
            ("backup_failed", "Profile storage busy "),
            ("backup_failed", {"reason": "Profile storage busy"}),
            ("busy", "Profile storage busy"),
            ("storage_failed", "Profile storage busy"),
        ):
            with self.subTest(error=error, detail=detail):
                self.peer.history.clear()
                self.peer.backup_rejections = [{"ok": False, "error": error, "detail": detail}]
                started = self.clock()
                with self.assertRaises(usb.DeviceError) as caught:
                    self.device.backup()
                self.assertEqual(str(caught.exception), f"Device rejected the command: {error}")
                self.assertEqual(len(self.peer.history), 1)
                self.assertEqual(self.peer.history[0][1], "backup")
                self.assertLess(self.clock() - started, .1)
                self.assertEqual(self.peer.commits, 0)

    def test_backup_lost_reply_after_busy_cannot_extend_retry_deadline(self):
        self.peer.mode = "maintenance"
        self.peer.backup_rejections = [
            {"ok": False, "error": "backup_failed", "detail": "Profile storage busy"}
        ]
        dispatch = self.peer.dispatch

        def lose_retry_reply(verb, args):
            if verb == "backup" and not self.peer.backup_rejections:
                self.peer.drop_always.add("backup")
            return dispatch(verb, args)

        started = self.clock()
        with patch.object(self.peer, "dispatch", side_effect=lose_retry_reply):
            with self.assertRaisesRegex(usb.TransportError, "No complete USB acknowledgement for backup"):
                self.device.backup()
        self.assertGreaterEqual(self.clock() - started, 30)
        self.assertLess(self.clock() - started, 30.1)
        requests = [request_id for request_id, verb, _ in self.peer.history if verb == "backup"]
        self.assertEqual(len(requests), 2)
        self.assertEqual(len(set(requests)), 2)
        self.assertEqual(self.peer.commits, 0)

    def test_backup_initial_transport_timeout_keeps_existing_budget_and_exact_retries(self):
        self.peer.mode = "maintenance"
        self.peer.drop_always.add("backup")
        started = self.clock()
        with self.assertRaisesRegex(usb.TransportError, "No complete USB acknowledgement for backup"):
            self.device.backup()
        self.assertGreaterEqual(self.clock() - started, 90)
        self.assertLess(self.clock() - started, 90.1)
        self.assertEqual(len(self.peer.history), 3)
        self.assertEqual(len({request_id for request_id, _, _ in self.peer.history}), 1)
        self.assertTrue(all(verb == "backup" for _, verb, _ in self.peer.history))
        self.assertEqual(self.peer.commits, 0)

    def test_actual_io_failure_closes_link_before_exact_retry(self):
        self.peer.write_error_once = True
        status = self.device.status()
        self.assertEqual(status["mode"], "normal")
        self.assertEqual(self.peer.closes, 1)
        self.assertEqual(len(self.peer.history), 1)

    def test_timeout_has_no_false_success_and_bounded_retries(self):
        self.peer.drop_always.add("status")
        with self.assertRaises(usb.TransportError):
            self.device.status()
        self.assertEqual(len(self.peer.history), 3)
        self.assertEqual(len({row[0] for row in self.peer.history}), 1)

    def test_explicit_two_second_status_probes_expire_before_startup_then_late_probe_works(self):
        clock = Clock()
        peer = StartingWireDevice(clock)
        device = usb.Device(usb.Client(peer, clock=clock, sleep=clock.sleep))
        with self.assertRaises(usb.TransportError):
            device.status(timeout=2.0)
        self.assertEqual(len(peer.startup_requests), 3)
        self.assertEqual(len({request for _, request in peer.startup_requests}), 1)
        self.assertEqual(peer.history, [])
        self.assertGreaterEqual(clock(), 6.0)
        self.assertLess(clock(), peer.ready_at)
        clock.sleep(peer.ready_at - clock())
        self.assertEqual(device.status(timeout=2.0, attempts=1)["mode"], "normal")
        self.assertEqual(peer.closes, 0)

    def test_default_status_waits_for_startup_without_extending_mutation_deadlines(self):
        clock = Clock()
        peer = StartingWireDevice(clock)
        client = usb.Client(peer, clock=clock, sleep=clock.sleep)
        device = usb.Device(client)
        self.assertEqual(device.status()["mode"], "normal")
        self.assertEqual(len(peer.startup_requests), 1)
        self.assertEqual(len(peer.history), 1)
        self.assertGreaterEqual(clock(), 8.0)
        self.assertLess(clock(), 8.2)
        self.assertEqual(peer.closes, 0)
        self.assertEqual(client.timeout, 2.0)
        peer.drop_always.add("maintenance")
        started = clock()
        with self.assertRaises(usb.TransportError):
            client.command("maintenance")
        self.assertGreaterEqual(clock() - started, 6.0)
        self.assertLess(clock() - started, 6.2)

    def test_set_slot_changes_only_requested_persistence_and_saves_original(self):
        before = deepcopy(self.peer.current)
        saved = self.directory / "before.json"
        args = self.args("set-slot", slot=1, persistence=2)
        args.backup_before = saved
        messages = []
        result = usb.perform(args, self.device, announce=messages.append)
        expected = deepcopy(before)
        expected["slots"][1]["alertPersist"] = 2
        self.assertTrue(usb.same_bundle(self.peer.current, expected))
        self.assertTrue(usb.same_bundle(json.loads(saved.read_bytes()), before))
        self.assertEqual(saved.stat().st_mode & 0o777, 0o600)
        self.assertEqual(self.peer.mode, "normal")
        self.assertEqual(result, {"stored": True, "readback_verified": True, "backup_pending": True,
                                  "normal_consumer_verified": True})
        self.assertFalse(any("private fixture" in message or "rawBytes" in message for message in messages))

    def test_restore_replaces_complete_catalog_and_preserves_all_values(self):
        original = bundle()
        original["profiles"].append({**deepcopy(original["profiles"][0]), "name": "OnlyBackup", "displayOn": False})
        original["slots"][0]["profile"] = "OnlyBackup"
        original["slots"][2]["volume"] = 0
        original["activeSlot"] = 2
        file = self.directory / "restore.json"
        file.write_bytes(usb.encode_bundle(original))
        self.peer.current["profiles"].append({**deepcopy(original["profiles"][0]), "name": "DeleteMe"})
        args = self.args("restore", file=file)
        args.backup_before = self.directory / "before-restore.json"
        result = usb.perform(args, self.device, announce=lambda _: None)
        self.assertTrue(result["readback_verified"])
        self.assertTrue(usb.same_bundle(self.peer.current, original))
        self.assertNotIn("DeleteMe", [entry["name"] for entry in self.peer.current["profiles"]])

    def test_v5_set_slot_and_readback_preserve_app_policy(self):
        current = usb.migrate_bundle(bundle_v4())
        policy = current["profiles"][0]["inTheBox"]
        policy["bands"]["k"] = {"muteOutside": True, "unmuteInside": True}
        policy["boxes"]["k"] = {"enabled": True, "lowerMHz": 23900, "upperMHz": 23900}
        policy["boxes"]["kaMid"]["enabled"] = False
        self.peer.current = deepcopy(current)
        args = self.args("set-slot", slot=0, persistence=5)
        args.backup_before = self.directory / "before-v5.json"
        self.assertTrue(usb.perform(args, self.device, announce=lambda _: None)["readback_verified"])
        expected = deepcopy(current)
        expected["slots"][0]["alertPersist"] = 5
        self.assertEqual(self.peer.current, expected)
        changed = deepcopy(expected)
        changed["profiles"][0]["inTheBox"]["bands"]["k"]["unmuteInside"] = False
        self.assertFalse(usb.same_bundle(changed, expected))
        self.assertEqual(json.loads(args.backup_before.read_bytes()), current)

    def test_historical_restores_upload_the_expected_post_reboot_bundles(self):
        for version in range(1, 5):
            with self.subTest(version=version):
                stem = f"v{version}"
                args = self.args("restore", file=PROFILE_FIXTURES / f"{stem}.input.json")
                args.backup_before = self.directory / f"{stem}.before.json"
                result = usb.perform(args, self.device, announce=lambda _: None)
                self.assertTrue(result["readback_verified"])
                self.assertTrue(result["normal_consumer_verified"])
                expected = json.loads((PROFILE_FIXTURES / f"{stem}.after-reboot.json").read_bytes())
                uploaded = json.loads(self.peer.upload)
                # Only catalog order is immaterial. Serialized comparison distinguishes
                # numeric and boolean values, including zero and false.
                for document in (expected, uploaded):
                    document["profiles"].sort(key=lambda profile: profile["name"])
                self.assertEqual(json.dumps(expected, sort_keys=True),
                                 json.dumps(uploaded, sort_keys=True))

    def test_shared_invalid_restores_send_no_usb_request(self):
        paths = sorted((PROFILE_FIXTURES / "rejected").glob("*.json"))
        self.assertTrue(paths)
        for path in paths:
            with self.subTest(file=path.name):
                args = self.args("restore", file=path)
                args.backup_before = self.directory / "before.json"
                with self.assertRaises(usb.ProfileError):
                    usb.perform(args, self.device, announce=lambda _: None)
                self.assertEqual(self.peer.history, [])
                self.assertFalse(args.backup_before.exists())

    def test_old_bundles_default_to_no_app_audio_actions(self):
        for original in (bundle(), bundle_v3(), bundle_v4()):
            migrated = usb.migrate_bundle(original)
            self.assertEqual(migrated["version"], 5)
            for profile in migrated["profiles"]:
                self.assertEqual(profile["schemaVersion"], 4)
                self.assertEqual(profile["inTheBox"], usb.default_in_the_box())

    def test_in_the_box_strict_shape_edges_and_disabled_range_validation(self):
        current = usb.migrate_bundle(bundle_v4())
        invalid = [lambda p: p.pop("inTheBox"),
                   lambda p: p["inTheBox"]["bands"]["k"].update(muteOutside=1),
                   lambda p: p["inTheBox"]["boxes"]["k"].update(lowerMHz=23899),
                   lambda p: p["inTheBox"]["boxes"]["k"].update(enabled=False, upperMHz=24251),
                   lambda p: p["inTheBox"]["boxes"]["x"].update(lowerMHz=10551),
                   lambda p: p["inTheBox"]["boxes"]["kaLow"].update(lowerMHz=33901, upperMHz=33900)]
        for mutate in invalid:
            changed = deepcopy(current)
            mutate(changed["profiles"][0])
            with self.assertRaises(usb.ProfileError):
                usb.validate_bundle(changed)

    def test_v4_set_slot_preserves_every_modifier_and_exact_original_backup(self):
        self.peer.current = bundle_v4()
        before = deepcopy(self.peer.current)
        saved = self.directory / "before-v4.json"
        args = self.args("set-slot", slot=0, persistence=5)
        args.backup_before = saved
        result = usb.perform(args, self.device, announce=lambda _: None)
        expected = usb.migrate_bundle(before)
        expected["slots"][0]["alertPersist"] = 5
        self.assertEqual(self.peer.current, expected)
        backed_up = json.loads(saved.read_bytes())
        self.assertEqual(backed_up, before)
        self.assertTrue(result["readback_verified"])
        self.assertTrue(result["normal_consumer_verified"])

    def test_v4_restore_and_readback_include_values_and_override_flags(self):
        original = bundle_v4()
        self.peer.mode = "maintenance"
        self.assertTrue(self.device.replace(original)["readback_verified"])
        self.assertEqual(self.peer.current, usb.migrate_bundle(original))
        for field, value in (("volume", 5), ("muteVolume", 1), ("darkMode", False)):
            changed = deepcopy(original)
            changed["slots"][1][field] = value
            self.assertFalse(usb.same_bundle(changed, original), field)
        changed = deepcopy(original)
        changed["slots"][1].update(volumeOverride=False, volume=255, muteVolume=255)
        self.assertFalse(usb.same_bundle(changed, original))
        changed = deepcopy(original)
        changed["slots"][2]["darkModeOverride"] = False
        self.assertFalse(usb.same_bundle(changed, original))

    def test_v4_invalid_or_missing_modifier_fields_are_rejected(self):
        invalid = ({"volumeOverride": 1}, {"darkModeOverride": "true"},
                   {"volume": -1}, {"muteVolume": 255}, {"volume": "6"},
                   {"volume": True}, {"volumeOverride": False}, {"darkModeOverride": False})
        for fields in invalid:
            with self.subTest(fields=fields):
                document = bundle_v4()
                document["slots"][1].update(fields)
                with self.assertRaises(usb.ProfileError):
                    usb.validate_bundle(document)
        for key in ("volumeOverride", "volume", "muteVolume", "darkModeOverride", "darkMode"):
            document = bundle_v4()
            del document["slots"][1][key]
            with self.assertRaises(usb.ProfileError):
                usb.validate_bundle(document)
        document = bundle_v4()
        document["profiles"][0]["schemaVersion"] = 4
        with self.assertRaises(usb.ProfileError):
            usb.validate_bundle(document)

    def test_v3_migration_explicitly_disables_unrecorded_slot_overrides(self):
        original = bundle_v3()
        migrated = usb.migrate_bundle(original)
        self.assertEqual(migrated["version"], usb.BUNDLE_VERSION)
        for old, new in zip(original["profiles"], migrated["profiles"]):
            self.assertEqual(new, {**old, "schemaVersion": 4, "inTheBox": usb.default_in_the_box()})
        for slot in migrated["slots"]:
            self.assertIs(slot["volumeOverride"], False)
            self.assertEqual((slot["volume"], slot["muteVolume"]), (255, 255))
            self.assertIs(slot["darkModeOverride"], False)
            self.assertIs(slot["darkMode"], False)
        self.assertTrue(usb.same_bundle(original, migrated))

    def test_schema_v3_64_definitions_and_maximum_description_round_trip_exactly(self):
        document = bundle_v3(description="d" * usb.MAX_DESCRIPTION_BYTES)
        raw = usb.encode_bundle(document)
        self.assertGreater(len(raw), 4096)
        self.assertLess(len(raw), usb.MAX_PAYLOAD)
        self.assertEqual(usb.validate_bundle(usb.parse_json(raw)), document)
        self.peer.mode = "maintenance"
        self.assertTrue(self.device.replace(document)["readback_verified"])
        self.assertTrue(usb.same_bundle(self.peer.current, document))

    def test_schema_v2_migration_preserves_legacy_display_off_and_volume_semantics(self):
        document = bundle_v3(definition_count=1)
        document["version"] = 2
        profile = document["profiles"][0]
        profile["schemaVersion"] = 2
        profile["detector"]["volume"] = {"policy": "temporary", "main": 7, "muted": 2}
        profile["detector"]["bluetoothLed"] = "unchanged"
        profile["detector"]["customFrequencies"] = "unchanged"
        document["slots"][1]["color"] = 0
        migrated = usb.migrate_bundle(document)
        self.assertEqual(migrated["slots"][1]["color"], 0x07E0)
        self.assertEqual(migrated["version"], usb.BUNDLE_VERSION)
        self.assertEqual(migrated["profiles"][0]["detector"]["bluetoothLed"], "off")
        self.assertEqual(migrated["profiles"][0]["detector"]["volume"]["feedback"], "none")
        self.assertEqual(migrated["profiles"][0]["detector"]["volume"]["disconnect"], "restore_saved")
        self.assertEqual(migrated["profiles"][0]["detector"]["customFrequencies"],
                         {"policy": "unchanged"})

    def test_legacy_v1_migration_splits_distinct_slot_commands_deterministically(self):
        document = bundle()
        document["slots"][0].update(mode=1, darkMode=False, muteToZero=False)
        document["slots"][1].update(mode=2, darkMode=True, muteToZero=True,
                                     volumeConfigured=True, volume=6, muteVolume=1)
        migrated = usb.migrate_bundle(document)
        self.assertEqual(migrated["version"], usb.BUNDLE_VERSION)
        self.assertNotEqual(migrated["slots"][0]["profile"], migrated["slots"][1]["profile"])
        by_name = {profile["name"]: profile for profile in migrated["profiles"]}
        dark = by_name[migrated["slots"][1]["profile"]]["detector"]
        self.assertEqual(dark["display"], "off")
        self.assertEqual(dark["bluetoothLed"], "off")
        self.assertEqual(dark["mode"], {"policy": "value", "value": 2})
        self.assertEqual(dark["volume"]["policy"], "temporary")

    def test_multibyte_legacy_migration_names_preserve_suffixes_and_match_byte_cap(self):
        source_name = "é" * 32  # Exactly 64 UTF-8 bytes.
        slot_suffix = " - Slot 2"
        expected_first = "é" * 27 + slot_suffix
        expected_second = "é" * 26 + slot_suffix + " #2"
        expected_tenth = "é" * 25 + slot_suffix + " #10"
        self.assertEqual(usb.migrated_name_candidate(source_name, slot_suffix, 1), expected_first)
        self.assertEqual(usb.migrated_name_candidate(source_name, slot_suffix, 2), expected_second)
        self.assertEqual(usb.migrated_name_candidate(source_name, slot_suffix, 10), expected_tenth)
        self.assertLessEqual(len(expected_second.encode("utf-8")), 64)
        self.assertLessEqual(len(expected_tenth.encode("utf-8")), 64)

        document = bundle()
        document["profiles"][0]["name"] = source_name
        document["profiles"][1]["name"] = expected_first  # Force deterministic #2 collision.
        for slot in document["slots"]:
            slot["profile"] = source_name
        document["slots"][0]["mode"] = 1
        document["slots"][1]["mode"] = 2
        for key in ("mode", "volumeConfigured", "volume", "muteVolume", "darkMode", "muteToZero"):
            document["slots"][2][key] = document["slots"][0][key]
        migrated = usb.migrate_bundle(document)
        self.assertEqual(migrated["slots"][0]["profile"], source_name)
        self.assertEqual(migrated["slots"][1]["profile"], expected_second)
        self.assertEqual(migrated["slots"][2]["profile"], source_name)
        usb.validate_bundle(migrated)

    def test_v1_migration_preserves_existing_fatfs_name_and_normalizes_default_colors(self):
        document = bundle()
        document["profiles"][0]["name"] = "École"
        document["profiles"][1]["name"] = "école - Slot 2"
        for slot in document["slots"]:
            slot.update(profile="École", color=0)
        migrated = usb.migrate_bundle(document)
        self.assertEqual(migrated["slots"][1]["profile"], "École - Slot 2 #2")
        self.assertIn("école - Slot 2", [p["name"] for p in migrated["profiles"]])
        self.assertEqual([s["color"] for s in migrated["slots"]], [0x400A, 0x07E0, 0x8410])
        self.assertEqual([s["color"] for s in document["slots"]], [0, 0, 0])

    def test_legacy_variants_preserve_legal_non_ascii_spaces_in_source_names(self):
        for source in ("Road\u00a0", "\u00a0_Road", "\u2003.Road"):
            with self.subTest(source=source):
                document = bundle()
                document["profiles"][0]["name"] = source
                existing = source + " - Slot 2"
                document["profiles"][1]["name"] = existing
                for slot in document["slots"]:
                    slot["profile"] = source
                migrated = usb.migrate_bundle(document)
                self.assertEqual([slot["profile"] for slot in migrated["slots"]],
                                 [source, existing + " #2", source + " - Slot 3"])
                self.assertIn(existing, [profile["name"] for profile in migrated["profiles"]])

    def test_filename_collisions_follow_device_single_codepoint_case_rules(self):
        document = bundle()
        document["profiles"][0]["name"] = "Straße"
        document["profiles"][1]["name"] = "Strasse"
        for slot in document["slots"]:
            slot["profile"] = "Straße"
        usb.validate_bundle(document)
        document["profiles"][1]["name"] = "straße"
        with self.assertRaisesRegex(usb.ProfileError, "Duplicate profile"):
            usb.validate_bundle(document)

    def test_modern_zero_slot_color_is_rejected(self):
        for document in (bundle_v3(), bundle_v4(), usb.migrate_bundle(bundle_v4())):
            document["slots"][0]["color"] = 0
            with self.subTest(version=document["version"]), self.assertRaises(usb.ProfileError):
                usb.migrate_bundle(document)

    def test_restore_rejects_noninteger_schema_and_definition_indices_before_device_io(self):
        for current in (False, True):
            for field, value in (("schemaVersion", 4.0 if current else 3.0), ("index", 0.0), ("index", False)):
                with self.subTest(current=current, field=field, value=value):
                    document = bundle_v3(2)
                    if current:
                        document = usb.migrate_bundle(document)
                    profile = document["profiles"][0]
                    target = profile if field == "schemaVersion" else profile["detector"]["customFrequencies"]["definitions"][0]
                    target[field] = value
                    path = self.directory / "input.json"
                    path.write_text(json.dumps(document))
                    with self.assertRaises(usb.ProfileError):
                        usb.perform(self.args("restore", file=path), None)

    def test_schema_v3_rejects_description_over_limit_and_malformed_definition_topology(self):
        for change in (
                lambda d: d["profiles"][0].update(description="x" * (usb.MAX_DESCRIPTION_BYTES + 1)),
                lambda d: d["profiles"][0]["detector"]["customFrequencies"]["definitions"][1].update(index=3),
                lambda d: d["profiles"][0]["detector"]["customFrequencies"]["definitions"][0].update(
                    lowerMHz=0, upperMHz=1),
                lambda d: d["profiles"][0]["detector"]["volume"].update(disconnect="invalid"),
                lambda d: d["profiles"][0]["detector"].update(extra=True)):
            document = bundle_v3()
            change(document)
            with self.assertRaises(usb.ProfileError):
                usb.encode_bundle(document)

    def test_extra_readback_profile_is_not_ignored(self):
        self.peer.extra_after_commit = True
        with self.device.maintenance():
            with self.assertRaisesRegex(usb.ProfileError, "does not match"):
                self.device.replace(bundle())

    def test_stored_readback_does_not_hide_wrong_normal_consumer(self):
        self.peer.wrong_normal_consumer = True
        args = self.args("set-slot", slot=1, persistence=3)
        args.backup_before = self.directory / "before.json"
        with self.assertRaisesRegex(usb.ProfileError, "Normal firmware"):
            usb.perform(args, self.device, announce=lambda _: None)
        self.assertEqual(self.peer.current["slots"][1]["alertPersist"], 3)
        self.assertEqual(self.peer.mode, "normal")

    def assert_final_drive_observation_rejected(self, changed):
        dispatch = self.peer.dispatch
        normal_reads = 0

        def status_after_return(verb, args):
            nonlocal normal_reads
            result = dispatch(verb, args)
            if verb == "status" and self.peer.mode == "normal" and self.peer.commits:
                normal_reads += 1
                result["driveReady"] = True
                if normal_reads == 1:
                    # Return to Drive is real, but this observation does not confirm
                    # the requested persistence. The next read has matching values.
                    result["persist"] = (result["persist"] + 1) % 6
                else:
                    result.update(changed)
            return result

        args = self.args("set-slot", slot=1, persistence=3)
        args.backup_before = self.directory / "before.json"
        with patch.object(self.peer, "dispatch", side_effect=status_after_return):
            with self.assertRaisesRegex(usb.ProfileError, "Normal firmware"):
                usb.perform(args, self.device, announce=lambda _: None)
        self.assertEqual((self.peer.commits, self.peer.mode, normal_reads), (1, "normal", 2))

    def test_parked_normal_runtime_cannot_confirm_profile_consumption(self):
        self.assert_final_drive_observation_rejected({"driveReady": False})

    def test_pre_edit_boot_status_cannot_confirm_post_reboot_consumption(self):
        self.assert_final_drive_observation_rejected({"boot": self.peer.boot})

    def test_replacement_firmware_cannot_confirm_original_normal_consumer(self):
        self.assert_final_drive_observation_rejected({"image": "abcdef456"})

    def test_stay_maintenance_and_original_maintenance_do_not_claim_normal_consumption(self):
        for start, stay in (("normal", True), ("maintenance", False)):
            self.peer.mode = start
            args = self.args("set-slot", slot=1, persistence=3)
            args.stay_maintenance = stay
            args.backup_before = self.directory / f"before-{start}.json"
            result = usb.perform(args, self.device, announce=lambda _: None)
            self.assertTrue(result["readback_verified"])
            self.assertFalse(result["normal_consumer_verified"])
            self.assertEqual(self.peer.mode, "maintenance")

    def test_lost_commit_ack_is_cached_once_and_missing_ack_is_not_success(self):
        self.peer.mode = "maintenance"
        self.peer.drop_once.add("commit")
        self.assertTrue(self.device.replace(bundle())["readback_verified"])
        self.assertEqual(self.peer.commits, 1)
        self.peer.drop_always.add("commit")
        with self.assertRaises(usb.TransportError):
            self.device.replace(bundle())
        self.assertEqual(self.peer.commits, 2)

    def test_backup_and_before_backup_never_overwrite_existing_file_or_symlink(self):
        existing = self.directory / "existing.json"
        existing.write_bytes(b"preserve this file")
        link = self.directory / "link.json"
        link.symlink_to(existing)
        for path in (existing, link):
            with self.assertRaises(FileExistsError):
                usb.save_private(path, b"replacement")
            self.assertEqual(existing.read_bytes(), b"preserve this file")
        args = self.args("set-slot", slot=0, persistence=3)
        args.backup_before = existing
        with self.assertRaises(FileExistsError):
            usb.perform(args, self.device)
        self.assertEqual(self.peer.commits, 0)

    def test_rejects_duplicate_unknown_fields_and_wrong_scalar_types(self):
        with self.assertRaises(usb.ProfileError):
            usb.parse_json(b'{"version":1,"version":1}')
        for change in (lambda d: d.update(extra=0), lambda d: d.update(activeSlot=True),
                       lambda d: d["slots"][0].update(alertPersist=6),
                       lambda d: d["profiles"][0].update(rawBytes=[True] * 6),
                       lambda d: d["profiles"][0].update(name="../escape"),
                       lambda d: d["profiles"][0].update(description="\ud800")):
            document = bundle()
            change(document)
            with self.assertRaises(usb.ProfileError):
                usb.encode_bundle(document)

    def test_serial_open_releases_rts_before_dtr_and_reenumeration_keeps_identity(self):
        events = []
        class Port:
            def open(self):
                events.append((self.port, self.dtr, self.rts))
            def close(self):
                events.append(("close", self.dtr, self.rts))
        first = SimpleNamespace(device="/fixture/one", vid=0x303A, pid=0x1001,
                                serial_number="fixture-serial", location="fixture-location")
        current = [first]
        ports = SimpleNamespace(comports=lambda: current)
        with patch.dict(sys.modules, {"serial": SimpleNamespace(Serial=Port),
                                      "serial.tools": SimpleNamespace(list_ports=ports)}):
            link = usb.SerialLink()
            link.open()
            link.close()
            current[:] = [SimpleNamespace(**{**vars(first), "device": "/fixture/two"})]
            link.open()
            link.close()
        self.assertEqual(events, [("/fixture/one", True, True), ("close", False, False),
                                  ("/fixture/two", True, True), ("close", False, False)])

    @unittest.skipUnless(os.name == "posix", "POSIX pyserial opening-order regression")
    def test_real_posix_open_avoids_native_usb_reset_combination(self):
        try:
            import serial
            import serial.serialposix as posix
            from serial.tools import list_ports
        except ImportError:
            self.skipTest("pyserial is an optional USB transport dependency")
        if not isinstance(serial.Serial(), posix.Serial):
            self.skipTest("serial.Serial does not use the POSIX backend")
        item = SimpleNamespace(device="/fixture/native-usb", vid=0x303A, pid=0x1001,
                               serial_number="fixture-serial", location="fixture-location")

        def exercise(previous_opening):
            state = {"dtr": True, "rts": True}
            transitions = []

            def open_descriptor(path, flags):
                self.assertEqual(path, item.device)
                state.update(dtr=True, rts=True)  # Driver's asserted open state.
                return 100

            def modem_ioctl(descriptor, command, argument, *unused):
                self.assertEqual(descriptor, 100)
                self.assertIn(command, (posix.TIOCMBIS, posix.TIOCMBIC))
                mask = struct.unpack("I", argument)[0]
                for name, bit in (("dtr", posix.TIOCM_DTR), ("rts", posix.TIOCM_RTS)):
                    if mask & bit:
                        state[name] = command == posix.TIOCMBIS
                transitions.append((state["dtr"], state["rts"]))
                return 0

            # Keep the real pyserial open() and modem-state methods. Only OS
            # descriptor operations and unrelated termios setup are replaced.
            with patch.object(list_ports, "comports", return_value=[item]), \
                    patch.object(posix.os, "open", side_effect=open_descriptor), \
                    patch.object(posix.os, "pipe", side_effect=[(200, 201), (202, 203)]), \
                    patch.object(posix.os, "close"), patch.object(posix.fcntl, "fcntl"), \
                    patch.object(posix.fcntl, "ioctl", side_effect=modem_ioctl), \
                    patch.object(posix.Serial, "_reconfigure_port"), \
                    patch.object(posix.Serial, "_reset_input_buffer"):
                if previous_opening:
                    port = serial.Serial()
                    port.port = item.device
                    port.dtr = False
                    port.rts = False
                    port.open()
                    port.close()
                else:
                    link = usb.SerialLink()
                    link.open()
                    self.assertEqual((link.serial.dtr, link.serial.rts), (False, False))
                    link.close()
            return transitions

        # False/True is the native USB reset combination. The negative control
        # proves this fixture distinguishes the previous DTR-first opening.
        self.assertIn((False, True), exercise(previous_opening=True))
        self.assertNotIn((False, True), exercise(previous_opening=False))

    def test_serial_open_and_line_setter_failures_close_the_unpublished_handle(self):
        for failure in ("pre_dtr", "pre_rts", "open", "release_rts", "release_dtr", "cancel"):
            with self.subTest(failure=failure):
                instances = []

                class Port:
                    def __init__(self):
                        self.opened = False
                        self.closes = 0
                        instances.append(self)

                    def __setattr__(self, name, value):
                        stage = ("release_" if self.__dict__.get("opened") else "pre_") + name
                        if name in ("dtr", "rts") and stage == failure:
                            raise OSError("line setter failed")
                        if name == "rts" and stage == "release_rts" and failure == "cancel":
                            raise KeyboardInterrupt("cancelled after open")
                        object.__setattr__(self, name, value)

                    def open(self):
                        self.opened = True
                        if failure == "open":
                            raise OSError("partial open failed")

                    def close(self):
                        self.closes += 1
                        self.opened = False

                ports = SimpleNamespace(comports=lambda: [])
                with patch.dict(sys.modules, {"serial": SimpleNamespace(Serial=Port),
                                              "serial.tools": SimpleNamespace(list_ports=ports)}):
                    link = usb.SerialLink("/fixture/native-usb")
                    with self.assertRaises(KeyboardInterrupt if failure == "cancel" else OSError):
                        link.open()
                self.assertIsNone(link.serial)
                self.assertEqual(len(instances), 1)
                self.assertEqual(instances[0].closes, 1)


if __name__ == "__main__":
    unittest.main()
