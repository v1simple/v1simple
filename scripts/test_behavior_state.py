"""Host-only recovery ownership, durable intent and semantic preservation checks."""
from copy import deepcopy
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import socket
import stat
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch
from urllib.parse import parse_qs, urlsplit

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
import behavior_state as state
from behavior_browser import COLOR_CONTROLS, TOGGLES


def snapshot():
    display = {key: index + 1 for index, key in enumerate(COLOR_CONTROLS)}
    display.update({key: False for key in TOGGLES})
    display["brightness"] = 200
    return {
        "backup": {"_type": "v1simple_backup", "_version": 1, "_timestamp": 10,
                   "timestamp": 10, "profiles": [{"name": "Zulu"}, {"name": "Alpha"}],
                   "brightness": 200, "unrelatedSetting": 7},
        "display": display,
        "quiet": {"stealthEnabled": False}, "audio": {"enabled": False},
        "obd": {"enabled": False}, "gps": {"enabled": False},
        "slots": {"schemaVersion": 4, "detectorConfigurationOwner": "profile",
                  "activeSlot": 0, "enabled": True, "slots": [
                      {"name": name, "profile": "", "color": index + 1,
                       "volumeConfigured": False, "volume": 0, "muteVolume": 0,
                       "darkModeConfigured": False, "darkMode": False,
                       "alertPersist": index, "priorityArrowOnly": False}
                      for index, name in enumerate(("DEFAULT", "HIGHWAY", "CITY"))]},
        "device": {"ap_ssid": "Fixture", "ap_password": "********", "proxy_name": "Fixture",
                   "isDefaultPassword": False, "proxy_ble": True, "alpEnabled": False,
                   "alpDisableV1LaserOnPush": False, "autoPowerOffMinutes": 0,
                   "apTimeoutMinutes": 0, "alpAlertPersistSec": 0,
                   "nvsDiag": {"ns": "settings-a", "valid": 1, "ver": 1, "bright": 200,
                               "proxy": True, "autoPush": True, "healthy": True}},
        "devices": {"count": 2, "devices": [
            {"address": "AA:BB:CC:00:00:02", "name": "B", "defaultProfile": 3, "connected": False},
            {"address": "AA:BB:CC:00:00:01", "name": "A", "defaultProfile": 0, "connected": False}]},
    }


def profiles():
    return {"format": "v1simple-profiles", "version": 5, "autoPushEnabled": True,
            "activeSlot": 0, "profiles": [], "slots": [
                {"name": name, "profile": "", "color": index + 1, "alertPersist": index,
                 "priorityArrowOnly": False, "volumeOverride": False, "volume": 255,
                 "muteVolume": 255, "darkModeOverride": False, "darkMode": False}
                for index, name in enumerate(("DEFAULT", "HIGHWAY", "CITY"))]}


IDENTITY = {"git": "123abcd", "image": "a" * 64, "mode": "normal"}
USB_IDENTITY = ["serial_number", "fixture", 0x303A, 0x1001]


class JournalTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name)
        self.journal = state.RecoveryJournal.create(
            self.directory, IDENTITY, snapshot(), profiles(), USB_IDENTITY)

    def reload(self):
        return state.RecoveryJournal.load(self.directory)

    def test_previous_journal_without_raw_checksum_can_still_recover(self):
        journal = self.reload()
        self.assertNotIn("usb_profiles_sha256", journal.value)
        self.assertEqual(journal.usb_differences(json.dumps(profiles(), indent=2).encode(), profiles()), [])

    def test_audio_intent_restores_only_owned_values_and_rejects_intervening_edits(self):
        baseline = snapshot()
        baseline["audio"] = {"voiceVolume": 31, "muteVoiceIfVolZero": False, "voiceAlertMode": 3}
        directory = self.directory / "audio"
        directory.mkdir()
        journal = state.RecoveryJournal.create(directory, IDENTITY, baseline, profiles(), USB_IDENTITY)
        journal.audio_intent(baseline["audio"], {"voiceVolume": 97})
        recovered = state.RecoveryJournal.load(directory)
        current = {**baseline["audio"], "voiceVolume": 97, "muteVoiceIfVolZero": True}
        self.assertEqual(recovered.audio_restore_patch(current), {"voiceVolume": 31})
        with self.assertRaises(state.Incomplete):
            recovered.audio_intent(current, {"muteVoiceIfVolZero": False})
        with self.assertRaises(state.Incomplete):
            recovered.audio_restore_patch({**current, "voiceVolume": 55})
        with self.assertRaises(state.Incomplete):
            recovered.audio_intent(current, {"voiceVolume": 101})

    def test_autopush_enable_recovery_keeps_slot_identity_and_separate_persistence(self):
        slots = snapshot()["slots"]
        self.journal.autopush_intent(slots, False)
        changed = deepcopy(slots)
        changed["enabled"] = False
        self.journal.validate_persistence_change(changed, 0)
        self.journal.persistence_intent(0, 3)
        changed["slots"][0]["alertPersist"] = 3
        self.assertEqual(self.reload().autopush_restore(changed), {"slot": 0, "enable": True})
        self.assertEqual(self.reload().persistence_restore(changed), [(0, 0)])
        changed["activeSlot"] = 1
        with self.assertRaises(state.Incomplete):
            self.reload().autopush_restore(changed)

    def test_replay_metadata_requires_fresh_capture_and_keeps_other_differences(self):
        capture = {"available": True, "address": "AA:BB:CC:DD:EE:FF", "provenance": {
            "capturedBootId": 8, "captureTimedOut": False, "sessionGeneration": 1}}
        with self.assertRaises(state.Incomplete):
            self.journal.admit_replay_target(capture, 7)
        self.journal.admit_replay_target(capture, 8)
        changed = snapshot()
        changed["backup"]["lastV1Address"] = capture["address"]
        drift, metadata = self.reload().restoration_differences(changed)
        self.assertEqual(drift, [])
        self.assertEqual(metadata["observed"], capture["address"])
        changed["backup"]["unrelatedSetting"] = 9
        self.assertEqual(self.reload().restoration_differences(changed)[0], ["backup.unrelatedSetting"])
        with self.assertRaises(state.Incomplete):
            self.journal.admit_replay_target({**capture, "address": "AA:BB:CC:DD:EE:00"}, 8)

    def test_profile_ownership_recovery_requires_exact_document_and_no_references(self):
        import usb_profiles
        baseline = snapshot()
        baseline["backup"]["profiles"] = []
        directory = self.directory / "profile"
        directory.mkdir()
        journal = state.RecoveryJournal.create(directory, IDENTITY, baseline, profiles(), USB_IDENTITY,
                                               profile_documents={})
        initial = {"schemaVersion": 4, "name": "bench-fixture", "description": "created",
                   "settings": {"bytes": [255] * 6}, "detector": usb_profiles.default_detector(),
                   "inTheBox": usb_profiles.default_in_the_box()}
        edited = {**initial, "description": "edited"}
        journal.profile_intent("create", None, initial)
        journal.profile_intent("edit", initial, edited)
        recovered = state.RecoveryJournal.load(directory)
        self.assertEqual(recovered.owned_profile({initial["name"]: initial}, baseline["slots"]), initial["name"])
        self.assertEqual(recovered.owned_profile({initial["name"]: edited}, baseline["slots"]), initial["name"])
        with self.assertRaises(state.Incomplete):
            recovered.owned_profile({initial["name"]: {**edited, "description": "someone else"}}, baseline["slots"])
        slots = deepcopy(baseline["slots"])
        slots["slots"][0]["profile"] = initial["name"]
        with self.assertRaises(state.Incomplete):
            recovered.owned_profile({initial["name"]: edited}, slots)
        # A host loss before the edit committed leaves the initial owned document.
        recovered.profile_intent("delete", initial, None)
        self.assertEqual(state.RecoveryJournal.load(directory).value["profile_intents"][-1]["before"], initial)

    def test_baseline_is_private_durable_and_not_aliased(self):
        self.assertEqual(stat.S_IMODE(self.journal.path.stat().st_mode), 0o600)
        self.assertEqual(self.reload().value, self.journal.value)
        self.journal.value["identity"]["git"] = "7654321"
        self.assertEqual(IDENTITY["git"], "123abcd")
        self.assertEqual(self.reload().value["identity"]["git"], "123abcd")

    def test_killed_writer_temporary_file_cannot_block_new_intent(self):
        stale = self.directory / "recovery.json.tmp"
        stale.write_text("interrupted writer")
        self.journal.display_intent({"freq": 0xF800})
        self.assertEqual(self.reload().value["display_intents"], [{"freq": 0xF800}])
        self.assertEqual(stale.read_text(), "interrupted writer")

    def test_failed_durable_intent_cannot_authorize_in_memory_restoration(self):
        before = deepcopy(self.journal.value)
        with patch.object(state.os, "replace", side_effect=OSError("fixture disk failure")):
            with self.assertRaises(OSError):
                self.journal.display_intent({"freq": 0xF800})
        self.assertEqual(self.journal.value, before)
        self.assertEqual(self.reload().value, before)
        self.assertEqual(list(self.directory.glob("*.tmp")), [])

    def test_display_recovery_owns_only_durably_recorded_fields(self):
        original = snapshot()["display"]
        self.journal.display_intent({"freq": 0xF800})
        recovered = self.reload()
        current = {**original, "freq": 0xF800, "bogey": 0x07E0}
        self.assertEqual(recovered.display_restore_patch(current), {"freq": original["freq"]})
        self.assertEqual(recovered.display_restore_patch(original), {})
        # Untouched fields survive the patch and remain visible to final comparison.
        restored = {**current, **recovered.display_restore_patch(current)}
        self.assertEqual(restored["bogey"], 0x07E0)
        self.assertEqual(state.differences(original, restored), ["bogey"])

    def test_display_recovery_accepts_each_owned_checkpoint_but_refuses_third_value(self):
        original = snapshot()["display"]
        for color in (0xF800, 0x07E0):
            self.journal.display_intent({"freq": color})
        for color in (original["freq"], 0xF800, 0x07E0):
            self.journal.display_restore_patch({**original, "freq": color})
        with self.assertRaises(state.Incomplete):
            self.journal.display_restore_patch({**original, "freq": 0x001F})

    def test_initial_display_change_cannot_adopt_and_overwrite_newer_setting(self):
        original = snapshot()["display"]
        self.journal.validate_display_change(original, {"freq": 0xF800})
        # Unrelated changed settings do not authorize overwriting a target field.
        self.journal.validate_display_change({**original, "bogey": 0x07E0}, {"freq": 0xF800})
        with self.assertRaises(state.Incomplete):
            self.journal.validate_display_change({**original, "freq": 0x001F}, {"freq": 0xF800})
        self.journal.display_intent({"freq": 0xF800})
        self.journal.validate_display_change({**original, "freq": 0xF800}, {"freq": 0x07E0})
        self.assertEqual(self.reload().value["display_intents"], [{"freq": 0xF800}])

    def test_unsupported_and_malformed_intents_are_never_persisted(self):
        before = deepcopy(self.journal.value)
        for value in ({}, {"unexpected": 1}, {"freq": True}, {"brightness": 0}):
            with self.subTest(value=value), self.assertRaises(ValueError):
                self.journal.display_intent(value)
        for slot, value in ((True, 1), (3, 1), (0, 6), (0, False)):
            with self.subTest(slot=slot, value=value), self.assertRaises(state.Incomplete):
                self.journal.persistence_intent(slot, value)
        self.assertEqual(self.reload().value, before)

    def test_persistence_recovery_preserves_unowned_rows_and_metadata(self):
        baseline = snapshot()["slots"]
        self.journal.persistence_intent(0, 3)
        current = deepcopy(baseline)
        current["slots"][0]["alertPersist"] = 3
        current["slots"][0]["name"] = "CHANGED"
        current["slots"][1]["alertPersist"] = 5
        self.assertEqual(self.reload().persistence_restore(current), [(0, 0)])
        self.assertEqual(self.reload().persistence_restore(baseline), [])

    def test_persistence_recovery_refuses_profile_slot_or_value_drift(self):
        self.journal.persistence_intent(0, 3)
        for change in (lambda s: s.update(activeSlot=1), lambda s: s.update(enabled=False),
                       lambda s: s["slots"][0].update(profile="Other"),
                       lambda s: s["slots"][0].update(alertPersist=4)):
            current = snapshot()["slots"]
            change(current)
            with self.assertRaises(state.Incomplete):
                self.journal.persistence_restore(current)

    def test_initial_persistence_change_cannot_adopt_newer_value_or_profile(self):
        original = snapshot()["slots"]
        self.journal.validate_persistence_change(original, 0)
        for change in (lambda s: s["slots"][0].update(alertPersist=3),
                       lambda s: s["slots"][0].update(profile="Other")):
            current = deepcopy(original)
            change(current)
            with self.assertRaises(state.Incomplete):
                self.journal.validate_persistence_change(current, 0)
        self.journal.persistence_intent(0, 3)
        current = deepcopy(original)
        current["slots"][0]["alertPersist"] = 3
        self.journal.validate_persistence_change(current, 0)

    def test_malformed_disk_journal_is_rejected_before_recovery(self):
        original = deepcopy(self.journal.value)
        mutations = [
            lambda v: v.update(schema=True), lambda v: v.pop("display_intents"),
            lambda v: v.update(identity={"git": None, "image": None, "mode": "normal"}),
            lambda v: v["identity"].update(mode="invalid"),
            lambda v: v.update(usb_identity=None), lambda v: v.update(usb_identity=["unknown", "x", 1, 2]),
            lambda v: v["baseline"]["display"].update(freq=0xF800),
            lambda v: v["display_intents"].append({"stealthEnabled": True}),
            lambda v: v["display_intents"].append({"brightness": False}),
            lambda v: v["persistence_intents"].append({"slot": -1, "value": 3}),
            lambda v: v["persistence_intents"].append({"slot": 0, "value": 3, "profile": "Other"}),
            lambda v: v.update(restoration="anything"),
        ]
        for mutation in mutations:
            value = deepcopy(original)
            mutation(value)
            self.journal.path.write_text(json.dumps(value))
            with self.subTest(value=value.get("schema")), self.assertRaises(state.Incomplete):
                self.reload()

    def test_duplicate_create_and_linked_journal_are_refused(self):
        with self.assertRaises(state.Incomplete):
            state.RecoveryJournal.create(self.directory, IDENTITY, snapshot(), profiles(), USB_IDENTITY)
        saved = self.directory / "saved.json"
        self.journal.path.rename(saved)
        self.journal.path.symlink_to(saved)
        with self.assertRaises(state.Incomplete):
            self.reload()
        with self.assertRaises(state.Incomplete):
            state.atomic_json(self.journal.path, {})

    def test_saved_connection_is_validated_before_any_recovery(self):
        self.journal.save(connection={"base_url": "http://fixture.local:8080", "ssid": "Fixture Bench"})
        self.assertEqual(self.reload().value["connection"]["ssid"], "Fixture Bench")
        for connection in (None, {}, {"base_url": "http://fixture.local", "ssid": ""},
                           {"base_url": "http://user@fixture.test", "ssid": "Fixture"},
                           {"base_url": "http://fixture.local/path", "ssid": "Fixture"},
                           {"base_url": "http://fixture.local", "ssid": "a" * 33}):
            with self.subTest(connection=connection), self.assertRaises(state.Incomplete):
                self.journal.save(connection=connection)


class SemanticTests(unittest.TestCase):
    def test_order_timestamps_and_nvs_namespace_are_the_only_normalizations(self):
        before, after = snapshot(), snapshot()
        after["backup"].update(_timestamp=20, timestamp=20)
        after["backup"]["profiles"].reverse()
        after["device"]["nvsDiag"]["ns"] = "settings-b"
        after["devices"]["devices"].reverse()
        self.assertEqual(state.semantic_snapshot(before), state.semantic_snapshot(after))
        self.assertEqual(before["backup"]["profiles"][0]["name"], "Zulu")
        for section, key, value, path in (
            ("backup", "unrelatedSetting", 9, "backup.unrelatedSetting"),
            ("device", "proxy_name", "Other", "device.proxy_name"),
        ):
            changed = deepcopy(after)
            changed[section][key] = value
            self.assertEqual(state.differences(state.semantic_snapshot(before), state.semantic_snapshot(changed)), [path])
        after["device"]["nvsDiag"]["healthy"] = False
        after["devices"]["devices"][0]["connected"] = True
        self.assertEqual(state.differences(state.semantic_snapshot(before), state.semantic_snapshot(after)),
                         ["device.nvsDiag.healthy", "devices.devices[0].connected"])

    def test_missing_partial_or_malformed_snapshot_refuses_all_writes(self):
        for change in (
            lambda s: s.pop("devices"), lambda s: s.update(slots=[]),
            lambda s: s["slots"].update(slots=[{}, {}, {}]),
            lambda s: s["slots"]["slots"][0].update(alertPersist=True),
            lambda s: s["backup"].update(profiles=[{}, {}]),
            lambda s: s["device"].pop("nvsDiag"),
            lambda s: s["devices"].update(count=3),
            lambda s: s["devices"]["devices"].append(s["devices"]["devices"][0]),
            lambda s: s["quiet"].update(extra=float("nan")),
        ):
            value = snapshot()
            change(value)
            with self.assertRaises(state.Incomplete):
                state.validate_snapshot(value)

    def test_missing_identity_never_equals_another_missing_identity(self):
        for actual, expected in (({}, {}), ({"git": None, "image": None}, {"git": None, "image": None}),
                                 (IDENTITY, {**IDENTITY, "image": "bad"}),
                                 (IDENTITY, {**IDENTITY, "git": "7654321"})):
            with self.assertRaises(state.Incomplete):
                state.verify_identity(actual, expected)
        state.verify_identity(IDENTITY, IDENTITY)

    def test_incomplete_evidence_cannot_publish_pass(self):
        self.assertEqual(state.result_status([{"result": "PASS"}], completed=True, restoration="verified"), "PASS")
        for checks, complete, restoration, error in (([], True, "verified", None),
                ([{"result": "PASS"}], False, "verified", None),
                ([{"result": "PASS"}], True, "unverified", None),
                ([{"result": "PASS"}], True, "verified", "lost"),
                ([{"result": "INCOMPLETE"}], True, "verified", None)):
            self.assertEqual(state.result_status(checks, completed=complete, restoration=restoration, error=error), "INCOMPLETE")


class DeviceTests(unittest.TestCase):
    def device(self, mode):
        device = state.HttpDevice("http://localhost:18765")
        current = snapshot()["slots"]
        history = []

        def request(endpoint, fields=None, *, timeout_s=None):
            history.append((endpoint, deepcopy(fields)))
            if fields is not None:
                if mode != "ignore":
                    current["slots"][fields["slot"]]["alertPersist"] = fields["alertPersist"]
                if mode == "lost":
                    raise TimeoutError("fixture lost reply after commit")
                if mode == "lost_without_commit":
                    current["slots"][fields["slot"]]["alertPersist"] = 0
                    raise TimeoutError("fixture lost reply before commit")
                return {"success": True}
            return deepcopy(current)

        device.request = request
        return device, current, history

    def test_uncertain_persistence_response_is_read_back_without_retry(self):
        for mode in ("normal", "lost"):
            device, _, history = self.device(mode)
            device.persistence(0, snapshot()["slots"], 3)
            self.assertEqual([method for _, method in history if method is not None],
                             [{"slot": 0, "profile": "", "alertPersist": 3, "clearProfile": True}])

    def test_unapplied_or_unconfirmed_persistence_cannot_pass(self):
        for mode, expected in (("ignore", state.BehaviorFailure), ("lost_without_commit", state.Incomplete)):
            device, _, history = self.device(mode)
            with self.assertRaises(expected):
                device.persistence(0, snapshot()["slots"], 3)
            self.assertEqual(len([1 for _, fields in history if fields is not None]), 1)

    def test_lost_noop_reply_cannot_be_confirmed_by_unchanged_readback(self):
        device, _, history = self.device("lost")
        with self.assertRaisesRegex(state.Incomplete, "outcome could not be confirmed"):
            device.persistence(0, snapshot()["slots"], 0)
        self.assertEqual(len([1 for _, fields in history if fields is not None]), 1)

    def test_matching_readback_does_not_replace_missing_post_receipt(self):
        device, current, history = self.device("normal")
        request = device.request

        def fail_recording(endpoint, fields=None, **kwargs):
            result = request(endpoint, fields, **kwargs)
            if fields is not None:
                raise state.DeviceReceiptError("Fixture lost the transport receipt")
            return result

        device.request = fail_recording
        with self.assertRaises(state.DeviceReceiptError):
            device.persistence(0, snapshot()["slots"], 3)
        self.assertEqual(current["slots"][0]["alertPersist"], 3)
        self.assertEqual([fields is not None for _, fields in history], [False, True, False])

    def test_busy_rejection_retries_only_after_unchanged_readback(self):
        device, current, history = self.device("normal")
        request = device.request
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "attempts.json"
            def busy_once(endpoint, fields=None, **kwargs):
                if fields is not None and not history:
                    raise AssertionError("Missing baseline read")
                if fields is not None and len([h for h in history if h[1] is not None]) == 0:
                    history.append((endpoint, deepcopy(fields)))
                    raise state.DeviceHttpError(endpoint, 409, {"error": "Profile storage busy; retry"})
                return request(endpoint, fields, **kwargs)
            device.request = busy_once
            with patch.object(state.time, "sleep"):
                device.persistence(0, snapshot()["slots"], 3, evidence_path=path)
            evidence = json.loads(path.read_text())
            self.assertEqual(evidence["result"], "PASS")
            self.assertEqual(len(evidence["attempts"]), 2)
            self.assertEqual(evidence["attempts"][0]["preservation"], "PASS")
            self.assertEqual(evidence["attempts"][0]["readback"], snapshot()["slots"])
            self.assertEqual(current["slots"][0]["alertPersist"], 3)

    def test_busy_rejection_that_changes_state_fails_without_retry(self):
        device, current, history = self.device("normal")
        request = device.request
        def corrupt_busy(endpoint, fields=None, **kwargs):
            if fields is not None:
                history.append((endpoint, deepcopy(fields)))
                current["slots"][1]["color"] = 23
                raise state.DeviceHttpError(endpoint, 409, {"error": "Profile storage busy; retry"})
            return request(endpoint, fields, **kwargs)
        device.request = corrupt_busy
        with self.assertRaisesRegex(state.BehaviorFailure, "Busy persistence rejection changed"):
            device.persistence(0, snapshot()["slots"], 3)
        self.assertEqual(len([h for h in history if h[1] is not None]), 1)

    def test_busy_rejection_that_changes_assigned_profile_fails_without_retry(self):
        device, current, history = self.device("normal")
        current["slots"][0]["profile"] = "Road"
        before = deepcopy(current)
        profile = {"name": "Road", "description": "original"}
        device.wait_profile_readable = lambda name, timeout: deepcopy(profile)
        request = device.request
        def corrupt_busy(endpoint, fields=None, **kwargs):
            if fields is not None:
                history.append((endpoint, deepcopy(fields)))
                profile["description"] = "changed during refusal"
                raise state.DeviceHttpError(endpoint, 409, {"error": "Profile storage busy; retry"})
            return request(endpoint, fields, **kwargs)
        device.request = corrupt_busy
        with self.assertRaisesRegex(state.BehaviorFailure, "changed the assigned profile"):
            device.persistence(0, before, 3)
        self.assertEqual(len([h for h in history if h[1] is not None]), 1)

    def test_other_http_rejection_never_authorizes_retry(self):
        # A matching readback can also be the setting that existed before a rejected POST.
        for value in (0, 3):
            with self.subTest(value=value), tempfile.TemporaryDirectory() as tmp:
                device, _, history = self.device("normal")
                request = device.request
                def other_rejection(endpoint, fields=None, **kwargs):
                    if fields is not None:
                        history.append((endpoint, deepcopy(fields)))
                        raise state.DeviceHttpError(endpoint, 409, {"error": "Profile is corrupt"})
                    return request(endpoint, fields, **kwargs)
                device.request = other_rejection
                path = Path(tmp) / "write.json"
                with self.assertRaisesRegex(state.Incomplete, "request was rejected"):
                    device.persistence(0, snapshot()["slots"], value, evidence_path=path)
                attempts = json.loads(path.read_text())["attempts"]
                self.assertEqual(len(attempts), 1)
                self.assertEqual(attempts[0]["response"]["status"], "rejected")
                self.assertEqual(attempts[0]["readback"], snapshot()["slots"])
                self.assertEqual(len([h for h in history if h[1] is not None]), 1)

    def test_initial_drift_or_bad_argument_never_writes(self):
        device, current, history = self.device("normal")
        current["slots"][1]["color"] = 77
        with self.assertRaises(state.Incomplete):
            device.persistence(0, snapshot()["slots"], 3)
        for slot, value in ((True, 3), (3, 3), (0, -1)):
            with self.assertRaises(state.Incomplete):
                device.persistence(slot, snapshot()["slots"], value)
        self.assertEqual([fields for _, fields in history if fields is not None], [])

    def test_unexpected_url_is_refused(self):
        device = state.HttpDevice("http://localhost:18765")
        for endpoint in ("https://other.invalid/", "/api/display/settings?reset=1", "/api/../settings"):
            with self.assertRaises(ValueError):
                device.request(endpoint, {})

    def test_profile_delete_encodes_the_shipping_json_contract_once(self):
        device = state.HttpDevice("http://localhost:18765")
        with patch.object(device, "_exchange", return_value={"success": True}) as opened:
            self.assertEqual(device.request("/api/v1/profile/delete", {"name": "Road + Test"}), {"success": True})
        self.assertEqual(opened.call_count, 1)
        method, endpoint, body, headers, _ = opened.call_args.args
        self.assertEqual((method, endpoint), ("POST", "/api/v1/profile/delete"))
        self.assertEqual(headers["Content-Type"], "application/json")
        self.assertEqual(headers["X-V1Simple-Request"], "maintenance-ui")
        self.assertEqual(json.loads(body), {"name": "Road + Test"})
        with patch.object(device, "_exchange") as opened:
            for fields in ({}, {"name": ""}, {"name": "../other"}, {"name": "Road", "other": True}):
                with self.assertRaises(ValueError):
                    device.request("/api/v1/profile/delete", fields)
            opened.assert_not_called()

    def test_backup_restore_posts_typed_json(self):
        device = state.HttpDevice("http://localhost:18765")
        fields = {"_type": "v1simple_backup", "_version": 20, "obdEnabled": False, "obdSavedAddress": ""}
        with patch.object(device, "_exchange", return_value={"success": True}) as opened:
            device.request("/api/settings/restore", fields)
        self.assertEqual(opened.call_count, 1)
        method, endpoint, body, headers, _ = opened.call_args.args
        self.assertEqual((method, endpoint), ("POST", "/api/settings/restore"))
        self.assertEqual(headers["Content-Type"], "application/json")
        self.assertEqual(headers["X-V1Simple-Request"], "maintenance-ui")
        self.assertEqual(json.loads(body), fields)

    def test_existing_setting_endpoints_keep_exact_form_encoding(self):
        device = state.HttpDevice("http://localhost:18765")
        for endpoint, fields, expected in (
                ("/api/display/settings", {"freq": 42}, {"freq": ["42"]}),
                ("/api/audio/settings", {"voiceVolume": 97}, {"voiceVolume": ["97"]}),
                ("/api/autopush/activate", {"slot": 0, "enable": False}, {"slot": ["0"], "enable": ["false"]}),
                ("/api/autopush/slot", {"slot": 0, "alertPersist": 3}, {"slot": ["0"], "alertPersist": ["3"]})):
            with self.subTest(endpoint=endpoint), patch.object(device, "_exchange", return_value={"success": True}) as opened:
                device.request(endpoint, fields)
                self.assertEqual(opened.call_count, 1)
                method, path, data, headers, _ = opened.call_args.args
                self.assertEqual((method, path), ("POST", endpoint))
                self.assertEqual(headers["Content-Type"], "application/x-www-form-urlencoded")
                self.assertEqual(parse_qs(data.decode()), expected)


class DeviceWireTests(unittest.TestCase):
    def setUp(self):
        self.requests, self.receipts = [], []
        self.stop = threading.Event()
        fixture = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_GET(self):
                data = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                fixture.requests.append((self.command, self.path, data))
                try:
                    fixture.respond(self)
                except (BrokenPipeError, ConnectionResetError):
                    pass

            do_POST = do_GET

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.thread = threading.Thread(target=self.server.serve_forever, kwargs={"poll_interval": .01})
        self.thread.start()
        self.addCleanup(self.close_server)
        self.device = state.HttpDevice(f"http://127.0.0.1:{self.server.server_port}")
        self.device.record_transport = self.receipts.append

    def close_server(self):
        self.stop.set()
        self.server.shutdown()
        self.thread.join()
        self.server.server_close()

    @staticmethod
    def header(status=200, extra=b""):
        return f"HTTP/1.1 {status} Fixture\r\nConnection: close\r\n".encode() + extra + b"\r\n"

    def response(self, body, *, status=200, length=None, extra=b""):
        length = len(body) if length is None else length
        wire = self.header(status, f"Content-Length: {length}\r\n".encode() + extra) + body
        self.respond = lambda request: request.wfile.write(wire)

    def test_short_framed_json_is_not_admitted_even_when_parseable(self):
        body = b'{"complete":true}'
        self.response(body, length=len(body) + 8)
        with self.assertRaises(state.DeviceTransportError) as caught:
            self.device.request("/api/autopush/slots")
        row, = self.receipts
        self.assertEqual(caught.exception.receipt, row)
        self.assertEqual((row["method"], row["route"], row["phase"], row["outcome"], row["status"]),
                         ("GET", "/api/autopush/slots", "response_body", "short_response", 200))
        self.assertEqual((row["framing"], row["expected_bytes"], row["received_bytes"]),
                         ("content_length", len(body) + 8, len(body)))

    def test_malformed_complete_json_diagnostics_exclude_query_headers_and_body(self):
        body = b'{"invalid":"BodyCredential"'
        self.response(body, extra=b"Set-Cookie: HeaderCredential\r\n")
        with self.assertRaises(state.DeviceTransportError) as caught:
            self.device.request("/api/v1/profile?name=PrivateProfile")
        row, = self.receipts
        self.assertEqual((row["route"], row["phase"], row["outcome"]),
                         ("/api/v1/profile", "decode", "malformed_json"))
        self.assertEqual(row["received_bytes"], row["expected_bytes"])
        diagnostics = str(caught.exception) + json.dumps(row)
        for forbidden in ("PrivateProfile", "HeaderCredential", "BodyCredential", "127.0.0.1"):
            self.assertNotIn(forbidden, diagnostics)

    def test_non_object_rejections_and_response_size_bound(self):
        for raw in (b"[]", b'{"error":"fixture"}', b'{"success":false}', b" " * 524289):
            with self.subTest(size=len(raw)):
                self.response(raw)
                with self.assertRaises(state.Incomplete):
                    self.device.request("/api/display/settings")
        self.assertEqual(self.receipts[-1]["outcome"], "response_too_large")
        self.assertEqual(self.receipts[-1]["expected_bytes"], 524289)

    def test_delete_http_rejection_retains_allowed_reason_without_resend(self):
        self.response(b'{"error":"Invalid JSON","message":"PrivateProfile"}', status=400)
        with self.assertRaises(state.DeviceHttpError) as caught:
            self.device.request("/api/v1/profile/delete", {"name": "PrivateProfile"})
        self.assertEqual(len(self.requests), 1)
        self.assertEqual(caught.exception.status, 400)
        self.assertEqual(caught.exception.payload, {"error": "Invalid JSON"})
        self.assertNotIn("PrivateProfile", str(caught.exception))
        self.assertEqual(self.receipts[0]["write_outcome"], "response_received")

    def test_receiver_error_and_unexpected_json_record_reply_without_confirming_write(self):
        for status, body in ((500, b'{"error":"server error"}'), (200, b"42")):
            self.response(body, status=status)
            with self.assertRaises(state.DeviceHttpError):
                self.device.request("/api/display/settings", {"freq": 42})
            self.assertEqual(self.receipts[-1]["write_outcome"], "response_received")
        self.assertEqual(len(self.requests), 2)

    def test_receipt_failure_keeps_primary_and_fails_closed_for_success(self):
        def fail_recording(_):
            raise OSError("fixture path with private details")

        self.device.record_transport = fail_recording
        self.response(b'{"success":true}', length=22)
        with self.assertRaises(state.DeviceTransportError) as caught:
            self.device.request("/api/display/settings")
        self.assertEqual(caught.exception.receipt["outcome"], "short_response")
        self.assertTrue(caught.exception.receipt["receipt_recording_failed"])
        self.assertIn("could not be recorded", str(caught.exception))
        self.assertNotIn("private details", str(caught.exception))

        # A new successful exchange must not mistake its caller's saved
        # transport exception for a failure of the new exchange.
        try:
            raise caught.exception
        except state.DeviceTransportError:
            self.response(b'{"success":true}')
            with self.assertRaises(state.DeviceReceiptError):
                self.device.request("/api/display/settings", {"freq": 42})
        self.assertEqual([request[0] for request in self.requests], ["GET", "POST"])

    def test_redirect_does_not_follow_or_expose_location(self):
        self.response(b"", status=307, extra=b"Location: /api/private?name=PrivateProfile\r\n")
        with self.assertRaises(state.DeviceTransportError) as caught:
            self.device.request("/api/display/settings", {"freq": 42})
        self.assertEqual(len(self.requests), 1)
        row, = self.receipts
        self.assertEqual((row["outcome"], row["status"], row["write_outcome"]), ("redirect_refused", 307, "ambiguous"))
        self.assertNotIn("PrivateProfile", str(caught.exception))

    def test_close_delimited_and_chunked_frames_are_distinguished(self):
        for extra, raw, framing in ((b"", b'{"x":1}', "connection_close"),
                (b"Transfer-Encoding: chunked\r\n", b'7\r\n{"x":1}\r\n0\r\n\r\n', "chunked")):
            wire = self.header(extra=extra) + raw
            self.respond = lambda request: request.wfile.write(wire)
            self.assertEqual(self.device.request("/api/display/settings"), {"x": 1})
            row = self.receipts[-1]
            self.assertEqual((row["framing"], row["expected_bytes"], row["received_bytes"]), (framing, None, 7))
        self.respond = lambda request: request.wfile.write(self.header(extra=b"Transfer-Encoding: chunked\r\n")
                                                          + b'7\r\n{"x":1}\r\n0\r\n')
        with self.assertRaises(state.DeviceTransportError) as caught:
            self.device.request("/api/display/settings")
        self.assertEqual(caught.exception.receipt["outcome"], "short_response")

    def test_conflicting_framing_never_reaches_json(self):
        for extra in (b"Content-Length: 7\r\nContent-Length: 8\r\n", b"Content-Length: 7\r\nTransfer-Encoding: chunked\r\n",
                      b"Content-Length: -1\r\n"):
            wire = self.header(extra=extra) + b'{"x":1}'
            self.respond = lambda request: request.wfile.write(wire)
            with self.assertRaises(state.DeviceTransportError) as caught:
                self.device.request("/api/display/settings")
            self.assertEqual(caught.exception.receipt["outcome"], "framing_error")

    def test_header_and_body_progress_share_the_absolute_deadline(self):
        for stage in ("response_headers", "response_body"):
            with self.subTest(stage=stage):
                def drip(request):
                    if stage == "response_headers":
                        request.wfile.write(b"HTTP/1.1 200 Fixture\r\nX-Test: ")
                    else:
                        request.wfile.write(self.header(extra=b"Content-Length: 24\r\n"))
                    for _ in range(24):
                        request.wfile.write(b" ")
                        if self.stop.wait(.035):
                            return
                self.respond = drip
                with self.assertRaises(state.DeviceTransportError) as caught:
                    self.device.request("/api/audio/settings", timeout_s=.2)
                row = caught.exception.receipt
                self.assertEqual((row["phase"], row["outcome"]), (stage, "slow_progress"))
                self.assertLess(row["elapsed_ms"], 550)
                self.assertGreater(row["wire_received_bytes"], 0)

    def test_no_body_progress_is_a_stall(self):
        def stall(request):
            request.wfile.write(self.header(extra=b"Content-Length: 24\r\n"))
            self.stop.wait(1)
        self.respond = stall
        with self.assertRaises(state.DeviceTransportError) as caught:
            self.device.request("/api/settings/backup", timeout_s=.2)
        row = caught.exception.receipt
        self.assertEqual((row["phase"], row["outcome"], row["received_bytes"]), ("response_body", "stalled", 0))
        self.assertLess(row["elapsed_ms"], 550)
        self.assertEqual(len(self.requests), 1)

    def test_dns_deadline_stops_before_post_dispatch(self):
        device = state.HttpDevice("http://localhost:18765")
        device.record_transport = self.receipts.append

        def resolve(*_, flags=0):
            if flags == socket.AI_NUMERICHOST:
                raise socket.gaierror(socket.EAI_NONAME, "not numeric")
            self.stop.wait(1)
            return []

        with patch.object(state.socket, "getaddrinfo", side_effect=resolve), patch.object(device, "_connect") as connect:
            with self.assertRaises(state.DeviceTransportError) as caught:
                device.request("/api/display/settings", {"freq": 42}, timeout_s=.1)
        row = caught.exception.receipt
        self.assertEqual((row["phase"], row["outcome"], row["write_outcome"]), ("resolve", "stalled", "not_dispatched"))
        self.assertLess(row["elapsed_ms"], 550)
        connect.assert_not_called()

    def test_ambiguous_slot_post_reads_back_once_without_replay(self):
        for committed, status, reply in ((True, 200, b'{"success":true}'),
                                          (False, 409, b'{"error":"Profile storage busy; retry"}')):
            with self.subTest(committed=committed, status=status):
                before = snapshot()["slots"]
                current = deepcopy(before)
                self.requests.clear()
                self.receipts.clear()

                def respond(request):
                    if request.command == "POST":
                        if committed:
                            current["slots"][0]["alertPersist"] = 3
                        header = self.header(status, extra=f"Content-Length: {len(reply) + 8}\r\n".encode())
                        request.wfile.write(header + reply)
                    else:
                        body = json.dumps(current).encode()
                        request.wfile.write(self.header(extra=f"Content-Length: {len(body)}\r\n".encode()) + body)

                self.respond = respond
                if committed:
                    self.device.persistence(0, before, 3)
                else:
                    with self.assertRaisesRegex(state.Incomplete, "outcome could not be confirmed"):
                        self.device.persistence(0, before, 3)
                self.assertEqual([row[0] for row in self.requests], ["GET", "POST", "GET"])
                self.assertEqual(parse_qs(self.requests[1][2].decode())["alertPersist"], ["3"])
                self.assertEqual((self.receipts[1]["outcome"], self.receipts[1]["write_outcome"]),
                                 ("short_response", "ambiguous"))


class SnapshotReadinessTests(unittest.TestCase):
    def setUp(self):
        self.device = state.HttpDevice("http://localhost:18765")
        self.clock, self.history = 0.0, []
        self.actions = ["busy", "ready"]
        self.failure_endpoint = state.ENDPOINTS["backup"]
        self.failure_status = 503
        self.failure_body = {"success": False, "error": "backup_snapshot_incomplete", "retryable": True}
        self.addCleanup(patch.stopall)
        patch.object(state.time, "monotonic", side_effect=lambda: self.clock).start()
        patch.object(state.time, "sleep", side_effect=self.sleep).start()
        patch.object(self.device, "_exchange", side_effect=self.exchange).start()

    def sleep(self, seconds):
        self.clock += seconds

    def exchange(self, method, path, body, headers, timeout):
        self.history.append((method, path, timeout, self.clock))
        self.clock += .01
        if path == self.failure_endpoint:
            action = self.actions.pop(0) if len(self.actions) > 1 else self.actions[0]
            if action == "busy":
                raise state.DeviceHttpError(path, self.failure_status, self.failure_body)
            if action == "late":
                self.clock += timeout
            if action == "network":
                raise TimeoutError("fixture transport timeout")
        key = next(key for key, endpoint in state.ENDPOINTS.items() if endpoint == path)
        return snapshot()[key]

    def test_shipping_retryable_backup_then_ready_returns_complete_snapshot_with_gets_only(self):
        self.assertEqual(self.device.snapshot(timeout_s=2), snapshot())
        self.assertEqual([row[1] for row in self.history],
                         [state.ENDPOINTS["backup"], *state.ENDPOINTS.values()])
        self.assertTrue(all(row[0] == "GET" for row in self.history))
        for _, _, budget, started in self.history:
            self.assertLessEqual(budget, 2 - started)

    def test_perpetual_retryable_backup_stops_at_one_fixed_deadline(self):
        self.actions = ["busy"]
        with self.assertRaisesRegex(state.Incomplete, "deadline"):
            self.device.snapshot(timeout_s=.6)
        self.assertAlmostEqual(self.clock, .6)
        self.assertTrue(all(row[0:2] == ("GET", state.ENDPOINTS["backup"]) for row in self.history))

    def test_other_status_body_endpoint_or_transport_failure_is_not_retried(self):
        scenarios = (
            (503, {**self.failure_body, "retryable": False}, "backup", "busy"),
            (503, {**self.failure_body, "retryable": 1}, "backup", "busy"),
            (503, {**self.failure_body, "success": 0}, "backup", "busy"),
            (503, {"error": "backup_snapshot_incomplete"}, "backup", "busy"),
            (503, {**self.failure_body, "error": "backup_snapshot_allocation_failed"}, "backup", "busy"),
            (503, {**self.failure_body, "unknown": True}, "backup", "busy"),
            (500, self.failure_body, "backup", "busy"),
            (503, self.failure_body, "display", "busy"),
            (503, self.failure_body, "backup", "network"),
        )
        for status, body, key, action in scenarios:
            with self.subTest(status=status, body=body, endpoint=key, action=action):
                self.history.clear()
                self.clock = 0
                self.failure_status, self.failure_body = status, body
                self.failure_endpoint = state.ENDPOINTS[key]
                self.actions = [action, "ready"]
                with self.assertRaises((state.DeviceHttpError, TimeoutError)):
                    self.device.snapshot(timeout_s=2)
                self.assertEqual(sum(row[1] == self.failure_endpoint for row in self.history), 1)

    def test_late_backup_or_late_final_snapshot_response_cannot_authorize_success(self):
        for key in ("backup", "devices"):
            with self.subTest(endpoint=key):
                self.history.clear()
                self.clock = 0
                self.failure_endpoint = state.ENDPOINTS[key]
                self.actions = ["late"]
                with self.assertRaisesRegex(state.Incomplete, "deadline"):
                    self.device.snapshot(timeout_s=2)

    def test_direct_write_with_same_error_is_never_polled(self):
        self.actions = ["busy", "ready"]
        with self.assertRaises(state.DeviceHttpError):
            self.device.request(state.ENDPOINTS["backup"], {})
        self.assertEqual(len(self.history), 1)
        self.assertEqual(self.history[0][0], "POST")


class ReadinessTests(unittest.TestCase):
    def setUp(self):
        from usb_profiles import default_in_the_box
        self.device = state.HttpDevice("http://localhost:18765")
        self.clock = 0.0
        self.name = "Road + Test"
        self.current = snapshot()["slots"]
        self.current["slots"][0]["profile"] = self.name
        self.expected = deepcopy(self.current)
        self.profile = {"schemaVersion": 4, "name": self.name, "description": "Fixture",
                        "settings": {"bytes": [1, 2, 3, 4, 5, 6]},
                        "detector": {"userSettings": "unchanged", "mode": {"policy": "unchanged"},
                                     "display": "unchanged", "volume": {"policy": "unchanged"},
                                     "bluetoothLed": "unchanged", "customFrequencies": {"policy": "unchanged"}},
                        "inTheBox": default_in_the_box()}
        self.readiness = ["busy", "ready"]
        self.post_mode = "success"
        self.history = []
        self.addCleanup(patch.stopall)
        patch.object(state.time, "monotonic", side_effect=lambda: self.clock).start()
        patch.object(state.time, "sleep", side_effect=self.sleep).start()
        patch.object(self.device, "_exchange", side_effect=self.exchange).start()

    def sleep(self, seconds):
        self.clock += seconds

    def exchange(self, method, endpoint, body, headers, timeout):
        self.history.append((method, endpoint, timeout, self.clock))
        path = urlsplit(endpoint).path
        if method == "GET" and path == "/api/v1/profile":
            self.assertEqual(parse_qs(urlsplit(endpoint).query), {"name": [self.name]})
            action = self.readiness.pop(0) if len(self.readiness) > 1 else self.readiness[0]
            self.clock += .05
            if action == "busy":
                raise state.DeviceHttpError(endpoint, 409, {"error": "Profile storage busy; retry"})
            if action == "other409":
                raise state.DeviceHttpError(endpoint, 409, {"error": "Profile is corrupt"})
            if action == "extra409":
                raise state.DeviceHttpError(endpoint, 409, {"error": "Profile storage busy; retry", "unknown": True})
            if action == "drift":
                self.current["slots"][0]["color"] = 99
            if action == "late":
                self.clock += timeout
            if action == "wrong_name":
                return {**self.profile, "name": "Other"}
            if action == "wrong_schema":
                return {**self.profile, "schemaVersion": 3}
            if action == "revision":
                return {**self.profile, "editRevision": "0123456789abcdef"}
            if action == "invalid_revision":
                return {**self.profile, "editRevision": 1}
            return deepcopy(self.profile)
        if method == "GET" and path == "/api/autopush/slots":
            return deepcopy(self.current)
        if method == "POST" and path == "/api/autopush/slot":
            fields = parse_qs(body.decode())
            self.assertEqual(set(fields), {"slot", "profile", "alertPersist"})
            if self.post_mode == "reject":
                raise state.DeviceHttpError(endpoint, 409, {"error": "Profile storage busy; retry"})
            self.current["slots"][0]["alertPersist"] = int(fields["alertPersist"][0])
            if self.post_mode == "lost":
                raise TimeoutError("fixture lost committed response")
            return {"success": True}
        raise AssertionError("Unexpected fixture request")

    def posts(self):
        return [row for row in self.history if row[0] == "POST"]

    def test_busy_profile_get_then_ready_permits_one_post_after_fresh_slots(self):
        self.device.persistence(0, self.expected, 3)
        self.assertEqual([urlsplit(row[1]).path for row in self.history],
                         ["/api/v1/profile", "/api/v1/profile", "/api/autopush/slots",
                          "/api/autopush/slot", "/api/autopush/slots"])
        self.assertEqual(len(self.posts()), 1)

    def test_profile_read_separates_edit_revision_from_semantic_document(self):
        self.readiness = ["revision"]
        self.assertEqual(self.device.wait_profile_readable(self.name), self.profile)
        self.readiness = ["invalid_revision"]
        with self.assertRaisesRegex(state.Incomplete, "Invalid profile readiness response"):
            self.device.wait_profile_readable(self.name)
        self.assertEqual(self.posts(), [])

    def test_perpetual_busy_has_fixed_budget_and_never_posts(self):
        self.readiness = ["busy"]
        with self.assertRaisesRegex(state.Incomplete, "deadline"):
            self.device.wait_profile_readable(self.name, timeout_s=.6)
        self.assertAlmostEqual(self.clock, .6)
        self.assertEqual(self.posts(), [])
        for _, _, timeout, started in self.history:
            self.assertLessEqual(timeout, .6 - started)
        self.clock = 0.0
        self.history.clear()
        with self.assertRaisesRegex(state.Incomplete, "deadline"):
            self.device.persistence(0, self.expected, 3)
        self.assertAlmostEqual(self.clock, 30.0)
        self.assertEqual(self.posts(), [])

    def test_other_409_or_extra_error_content_stops_without_retry_or_post(self):
        for action in ("other409", "extra409"):
            self.history.clear()
            self.readiness = [action, "ready"]
            with self.assertRaises(state.DeviceHttpError):
                self.device.persistence(0, self.expected, 3)
            self.assertEqual(len(self.history), 1)
            self.assertEqual(self.posts(), [])

    def test_slot_drift_while_waiting_prevents_post(self):
        self.readiness = ["busy", "drift"]
        with self.assertRaisesRegex(state.Incomplete, "changed before"):
            self.device.persistence(0, self.expected, 3)
        self.assertEqual(self.posts(), [])

    def test_success_after_deadline_or_wrong_profile_cannot_authorize_post(self):
        for action in ("late", "wrong_name", "wrong_schema"):
            self.history.clear()
            self.readiness = [action]
            with self.assertRaises(state.Incomplete):
                self.device.wait_profile_readable(self.name, timeout_s=.5)
            self.assertEqual(self.posts(), [])
            self.assertEqual(len(self.history), 1)

    def test_lost_post_response_uses_readback_without_post_retry(self):
        self.post_mode = "lost"
        self.device.persistence(0, self.expected, 3)
        self.assertEqual(len(self.posts()), 1)
        self.assertEqual(self.current["slots"][0]["alertPersist"], 3)

    def test_busy_post_refusals_are_bounded_and_preserve_state(self):
        self.post_mode = "reject"
        with self.assertRaisesRegex(state.Incomplete, 'busy refusals preserved state'):
            self.device.persistence(0, self.expected, 3)
        self.assertEqual(len(self.posts()), 3)
        self.assertEqual(self.current, self.expected)

    def test_only_exact_read_only_profile_query_is_allowed(self):
        for endpoint, fields in (("/api/v1/profile?name=Road&name=Other", None),
                                  ("/api/v1/profile?name=Road&extra=1", None),
                                  ("/api/v1/profile?name=Road", {}),
                                  ("/api/autopush/slots?name=Road", None),
                                  ("/api/v1/profile?name=../Other", None)):
            with self.assertRaises(ValueError):
                self.device.request(endpoint, fields)
        self.assertEqual(self.history, [])

    def test_rejection_details_are_bounded_and_exclude_unrelated_content(self):
        error = state.DeviceHttpError("/api/v1/profile?name=PrivateName", 409,
                                      {"error": "body echo of PrivateName", "secret": "unrelated"})
        self.assertEqual(error.payload, {})
        self.assertNotIn("PrivateName", str(error))
        self.assertNotIn("unrelated", str(error))


if __name__ == "__main__":
    unittest.main()
