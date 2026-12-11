#!/usr/bin/env python3
"""Host-only association/USB ordering tests with entirely simulated commands."""
from pathlib import Path
from types import SimpleNamespace
import subprocess
import sys
import threading
import time
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
import run_window as window
import behavior_bench as bench
from test_behavior_bench import Clock, IDENTITY, snapshot


class WaitingProcess:
    def __init__(self, command, *, entered, processes, **kwargs):
        self.command = command
        self.entered = entered
        self.stopped = threading.Event()
        self.returncode = None
        processes.append(self)

    def communicate(self, timeout):
        if self.command[-1] == "-listallhardwareports":
            self.returncode = 0
            return "Hardware Port: Wi-Fi\nDevice: en0\n", ""
        self.entered.set()
        if self.stopped.wait(min(timeout, .01)):
            self.returncode = -15
            return "", ""
        raise subprocess.TimeoutExpired("fixture command", timeout)

    def poll(self):
        return self.returncode

    def terminate(self):
        self.stopped.set()

    def kill(self):
        self.stopped.set()


class AssociationTests(unittest.TestCase):
    def worker(self, *, deadline=None):
        self.entered = threading.Event()
        self.processes = []
        def factory(command, **kwargs):
            return WaitingProcess(command, entered=self.entered, processes=self.processes, **kwargs)
        return window.MaintenanceAssociation(ssid="Fixture", deadline=deadline or time.monotonic() + 5,
                                             process_factory=factory)

    def test_http_can_recover_while_host_query_waits_and_close_reaps_every_command(self):
        worker = self.worker()
        worker.start()
        self.assertTrue(self.entered.wait(1))
        # Simulated read-only route recovery need not wait for a masked SSID query.
        self.assertTrue(worker._thread.is_alive())
        worker.close()
        self.assertFalse(worker._thread.is_alive())
        self.assertTrue(all(process.poll() is not None for process in self.processes))
        worker.close()
        self.assertTrue(all(command.command[0] == "/usr/sbin/networksetup" for command in self.processes))

    def test_deadline_stops_command_and_worker_before_reuse(self):
        worker = self.worker()
        worker.start()
        self.assertTrue(self.entered.wait(1))
        worker.limit_deadline(time.monotonic() - 1)
        worker._thread.join(timeout=1)
        worker.close()
        self.assertFalse(worker._thread.is_alive())
        self.assertTrue(all(process.poll() is not None for process in self.processes))

    def test_cancellation_escalates_to_kill_and_confirms_exit(self):
        entered, processes = threading.Event(), []
        class Uncooperative(WaitingProcess):
            def terminate(self):
                self.terminate_called = True
            def kill(self):
                self.kill_called = True
                super().kill()
        def factory(command, **kwargs):
            return Uncooperative(command, entered=entered, processes=processes, **kwargs)
        worker = window.MaintenanceAssociation(ssid="Fixture", deadline=time.monotonic() + 5,
                                               process_factory=factory)
        worker.start()
        self.assertTrue(entered.wait(1))
        worker.close()
        self.assertTrue(any(getattr(process, "kill_called", False) for process in processes))
        self.assertTrue(all(process.poll() is not None for process in processes))
        self.assertFalse(worker._thread.is_alive())

    def test_worker_failure_never_exposes_command_or_password(self):
        entered = threading.Event()
        def broken(*args, **kwargs):
            entered.set()
            raise RuntimeError("sensitive-password-in-command")
        worker = window.MaintenanceAssociation(ssid="Fixture", deadline=time.monotonic() + 1,
                                               process_factory=broken)
        worker.start()
        self.assertTrue(entered.wait(1))
        with self.assertRaisesRegex(RuntimeError, "worker failed") as caught:
            worker.close()
        self.assertNotIn("sensitive", str(caught.exception))
        self.assertFalse(worker._thread.is_alive())


class SharedModeTests(unittest.TestCase):
    def runner(self):
        runner = bench.Runner.__new__(bench.Runner)
        runner.args = SimpleNamespace(shared_session=object())
        runner.status = Mock(return_value=dict(IDENTITY))
        runner.expected = {key: IDENTITY[key] for key in ("git", "image")}
        runner.device = SimpleNamespace(mode_timeout=45,
            mode=Mock(return_value={**IDENTITY, "mode": "maintenance", "boot": 2}))
        runner.http = SimpleNamespace(display=Mock(return_value=snapshot()["display"]))
        runner.connection = {"ssid": "Fixture"}
        runner.verify_http_peer = Mock()
        runner.check_cancelled = None
        return runner

    def test_worker_starts_before_usb_and_closes_before_final_http_and_nonce(self):
        runner = self.runner()
        events = []
        worker = Mock()
        worker.start.side_effect = lambda: events.append("host-start")
        worker.close.side_effect = lambda: events.append("host-joined")
        runner.device.mode.side_effect = lambda *args: (events.append("usb-mode") or {**IDENTITY, "mode": "maintenance", "boot": 2})
        runner.http.display.side_effect = lambda **kw: events.append("http")
        runner.verify_http_peer.side_effect = lambda deadline: events.append("nonce-usb-proof")
        with patch.object(bench, "MaintenanceAssociation", return_value=worker):
            self.assertEqual(runner.mode("maintenance")["mode"], "maintenance")
        self.assertEqual(events, ["host-start", "usb-mode", "http", "host-joined", "http", "nonce-usb-proof"])
        runner.device.mode.assert_called_once()
        worker.close.assert_called_once()

    def test_cancel_and_failed_usb_transition_join_worker_before_propagating(self):
        for stage in ("usb", "cancel"):
            runner = self.runner()
            worker = Mock()
            if stage == "usb":
                runner.device.mode.side_effect = RuntimeError("USB unavailable")
            else:
                runner.check_cancelled = Mock(side_effect=KeyboardInterrupt("stop"))
            with self.subTest(stage=stage), patch.object(bench, "MaintenanceAssociation", return_value=worker):
                with self.assertRaises((RuntimeError, KeyboardInterrupt)):
                    runner.mode("maintenance")
            worker.close.assert_called_once()
            runner.verify_http_peer.assert_not_called()

    def test_unjoined_worker_cannot_authorize_nonce_or_another_mode_switch(self):
        runner = self.runner()
        worker = Mock()
        worker.close.side_effect = RuntimeError("host command did not exit")
        with patch.object(bench, "MaintenanceAssociation", return_value=worker):
            with self.assertRaisesRegex(RuntimeError, "did not exit"):
                runner.mode("maintenance")
        runner.verify_http_peer.assert_not_called()
        runner.device.mode.assert_called_once()

    def test_wrong_peer_http_cannot_replace_selected_usb_nonce_proof(self):
        runner = self.runner()
        clock = Clock()
        runner.verify_http_peer = bench.Runner.verify_http_peer.__get__(runner)
        def rejected_route(endpoint, **kwargs):
            raise bench.DeviceHttpError(endpoint, 404, {})
        runner.http.request = Mock(side_effect=rejected_route)
        runner.link = Mock()
        def stale(count):
            clock.sleep(.1)
            return b"[HTTP] REJECT unlisted static path /api/bench-peer-stale\n"
        runner.link.read.side_effect = stale
        worker = Mock()
        with patch.object(bench.time, "monotonic", clock), patch.object(bench.time, "sleep", clock.sleep), \
                patch.object(bench, "MaintenanceAssociation", return_value=worker):
            with self.assertRaises(bench.Incomplete):
                runner.mode("maintenance")
        runner.device.mode.assert_called_once()
        self.assertGreater(runner.http.request.call_count, 1)
        paths = [call.args[0] for call in runner.http.request.call_args_list]
        self.assertEqual(len(paths), len(set(paths)))
        self.assertLessEqual(clock(), bench.MAINTENANCE_JOIN_SECONDS + .1)

    def test_close_that_exhausts_budget_cannot_authorize_final_http_or_nonce(self):
        runner = self.runner()
        clock = Clock()
        worker = Mock()
        worker.close.side_effect = lambda: clock.sleep(bench.MAINTENANCE_JOIN_SECONDS + .1)
        with patch.object(bench.time, "monotonic", clock), patch.object(bench.time, "sleep", clock.sleep), \
                patch.object(bench, "MaintenanceAssociation", return_value=worker):
            with self.assertRaises(bench.Incomplete):
                runner.mode("maintenance")
        runner.http.display.assert_called_once()
        runner.verify_http_peer.assert_not_called()
        worker.close.assert_called_once()

    def test_expired_budget_cannot_admit_even_a_valid_http_response(self):
        runner = self.runner()
        clock = Clock()
        def late(**kwargs):
            clock.sleep(bench.MAINTENANCE_JOIN_SECONDS + .1)
            return snapshot()["display"]
        runner.http.display.side_effect = late
        worker = Mock()
        with patch.object(bench.time, "monotonic", clock), patch.object(bench.time, "sleep", clock.sleep), \
                patch.object(bench, "MaintenanceAssociation", return_value=worker):
            with self.assertRaises(bench.Incomplete):
                runner.mode("maintenance")
        runner.verify_http_peer.assert_not_called()
        worker.close.assert_called_once()


if __name__ == "__main__":
    unittest.main()
