#!/usr/bin/env python3
"""Real local PTYs exercise responsive serial replies without opening a DUT."""
import json
import os
from pathlib import Path
import select
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import Mock

try:
    import pty
    import serial
except ImportError:
    pty = serial = None

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
import usb_profiles as usb
from behavior_bench import LoggedLink


class ReadAvailableTests(unittest.TestCase):
    def test_reads_only_first_byte_and_available_remainder_within_count(self):
        link = usb.SerialLink()
        link.serial = Mock(in_waiting=20)
        link.serial.read.side_effect = [b"a", b"bcde"]
        self.assertEqual(link.read_available(5), b"abcde")
        self.assertEqual([call.args for call in link.serial.read.call_args_list], [(1,), (4,)])

    def test_empty_first_read_keeps_no_data_timeout_and_never_drains(self):
        link = usb.SerialLink()
        link.serial = Mock()
        link.serial.read.return_value = b""
        self.assertEqual(link.read_available(256), b"")
        link.serial.read.assert_called_once_with(1)

    def test_zero_and_single_byte_counts_preserve_driver_behavior(self):
        for count in (0, 1):
            link = usb.SerialLink()
            link.serial = Mock()
            link.serial.read.return_value = b"" if count == 0 else b"x"
            self.assertEqual(link.read_available(count), b"" if count == 0 else b"x")
            link.serial.read.assert_called_once_with(count)


@unittest.skipUnless(serial is not None and os.name == "posix", "local PTY requires pyserial on POSIX")
class PtyReplyTests(unittest.TestCase):
    def setUp(self):
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.master, self.slave = pty.openpty()
        self.addCleanup(os.close, self.master)
        self.addCleanup(os.close, self.slave)
        self.port = serial.Serial(os.ttyname(self.slave), baudrate=115200, timeout=.1, write_timeout=1)
        self.addCleanup(self.port.close)

    def test_real_pty_fragmented_replies_preserve_ids_bytes_logs_and_partial_writes(self):
        self.stop = threading.Event()
        expected, errors = [], []
        def respond():
            buffer = bytearray()
            try:
                while not self.stop.is_set():
                    if not select.select([self.master], [], [], .05)[0]:
                        continue
                    buffer.extend(os.read(self.master, 4096))
                    while b"\n" in buffer:
                        line, _, tail = buffer.partition(b"\n")
                        buffer = bytearray(tail)
                        if not line:
                            continue
                        parts = line.decode().split()
                        request_id, offset = int(parts[1]), int(parts[3])
                        stale = f'@V1USB1 {request_id-1} {{"ok":true,"offset":-1}}\n'.encode()
                        body = {"ok": True, "offset": offset, "data": bytes([offset % 256]).hex() * 64}
                        reply = b"runtime log before reply\n" + stale + f'@V1USB1 {request_id} '.encode() + json.dumps(body, separators=(",", ":")).encode() + b"\r\n"
                        expected.append(reply)
                        for low, high in ((0, 7), (7, 31), (31, len(reply))):
                            os.write(self.master, reply[low:high])
                            self.stop.wait(.001)
            except BaseException as exc:
                errors.append(exc)
        thread = threading.Thread(target=respond)
        thread.start()
        try:
            log = self.directory / "usb.ndjson"
            link = LoggedLink(os.ttyname(self.slave), log)
            link.serial = self.port
            link.responsive_reads = True
            real_write = link.write
            link.write = lambda raw: real_write(raw[:7])
            client = usb.Client(link, timeout=1, attempts=1)
            for offset in range(0, 64 * 8, 64):
                reply = client.command("read", offset)
                self.assertEqual(reply["offset"], offset)
                self.assertEqual(reply["data"], bytes([offset % 256]).hex() * 64)
            link.finish()
        finally:
            self.stop.set()
            thread.join(timeout=1)
        self.assertFalse(thread.is_alive())
        self.assertEqual(errors, [])
        received = b"".join(bytes.fromhex(json.loads(line)["bytes_hex"]) for line in log.read_text().splitlines())
        self.assertEqual(received, b"".join(expected))
        times = [json.loads(line)["host_monotonic_ns"] for line in log.read_text().splitlines()]
        self.assertTrue(all(b >= a for a, b in zip(times, times[1:])))

    def test_no_data_timeout_and_cancel_read_remain_supported(self):
        link = usb.SerialLink()
        link.serial = self.port
        before = time.monotonic()
        self.assertEqual(link.read_available(256), b"")
        self.assertGreaterEqual(time.monotonic() - before, .08)
        self.assertEqual(self.port.timeout, .1)
        result = []
        started = threading.Event()
        def read():
            started.set()
            result.append(link.read_available(256))
        thread = threading.Thread(target=read)
        thread.start()
        self.assertTrue(started.wait(1))
        self.port.cancel_read()
        thread.join(timeout=1)
        self.assertFalse(thread.is_alive())
        self.assertEqual(result, [b""])
        os.write(self.master, b"next bytes")
        received = bytearray()
        until = time.monotonic() + 1
        while len(received) < 10 and time.monotonic() < until:
            received.extend(link.read_available(10 - len(received)))
        self.assertEqual(received, b"next bytes")


if __name__ == "__main__":
    unittest.main()
