#!/usr/bin/env python3
"""Run one command in its own process group while teeing and cleaning up."""

from __future__ import annotations

import argparse
import os
import signal
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import BinaryIO

from artifact_privacy import redact_artifact_bytes


MANAGED_SHUTDOWN_GRACE_SECONDS = 70.0
MANAGED_V1_RADIO_LEASE_FD_ENV = "V1SIMPLE_MANAGED_V1_LEASE_FD"


def inherited_pass_fds() -> tuple[int, ...]:
    """Preserve the controller-owned radio lease through this wrapper."""
    raw = os.environ.get(MANAGED_V1_RADIO_LEASE_FD_ENV)
    if raw is None:
        return ()
    try:
        descriptor = int(raw, 10)
    except ValueError as exc:
        raise ValueError(
            f"{MANAGED_V1_RADIO_LEASE_FD_ENV} must be a canonical open descriptor"
        ) from exc
    if descriptor < 3 or raw != str(descriptor):
        raise ValueError(
            f"{MANAGED_V1_RADIO_LEASE_FD_ENV} must be a canonical open descriptor"
        )
    try:
        os.fstat(descriptor)
    except OSError as exc:
        raise ValueError(
            f"{MANAGED_V1_RADIO_LEASE_FD_ENV} does not name an open descriptor"
        ) from exc
    return (descriptor,)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stdout", required=True)
    parser.add_argument("--stderr", required=True)
    parser.add_argument("--combined", required=True)
    parser.add_argument(
        "--quiet",
        action="store_true",
        help="write sanitized logs without copying child output to the terminal",
    )
    parser.add_argument("--terminal-prefix", action="append", default=[],
                        help="with --quiet, still show sanitized lines starting with this prefix")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if args.command and args.command[0] == "--":
        args.command = args.command[1:]
    if not args.command:
        parser.error("a command is required after --")
    return args


def copy_stream(
    source: BinaryIO,
    terminal: BinaryIO | None,
    own_log: BinaryIO,
    combined_log: BinaryIO,
    combined_lock: threading.Lock,
    terminal_prefixes: tuple[bytes, ...] | None = None,
) -> None:
    while True:
        chunk = source.readline()
        if not chunk:
            break
        safe_chunk = redact_artifact_bytes(chunk)
        if terminal is not None and (terminal_prefixes is None or safe_chunk.startswith(terminal_prefixes)):
            terminal.write(safe_chunk)
            terminal.flush()
        own_log.write(safe_chunk)
        own_log.flush()
        with combined_lock:
            combined_log.write(safe_chunk)
            combined_log.flush()


def main() -> int:
    args = parse_args()
    for raw_path in (args.stdout, args.stderr, args.combined):
        Path(raw_path).resolve().parent.mkdir(parents=True, exist_ok=True)

    shutdown_status = 0
    shutdown_at = 0.0
    termination_forwarded = False
    process: subprocess.Popen[bytes] | None = None

    def begin_shutdown(status: int) -> None:
        nonlocal shutdown_status, shutdown_at, termination_forwarded
        if shutdown_status:
            return
        shutdown_status = status
        shutdown_at = time.monotonic()
        if process is not None and process.poll() is None:
            try:
                os.killpg(process.pid, signal.SIGTERM)
                termination_forwarded = True
            except OSError:
                pass

    def handle_signal(signum: int, _frame: object) -> None:
        begin_shutdown(128 + signum)

    for signum in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(signum, handle_signal)

    with (
        Path(args.stdout).open("wb") as stdout_log,
        Path(args.stderr).open("wb") as stderr_log,
        Path(args.combined).open("ab") as combined_log,
    ):
        try:
            pass_fds = inherited_pass_fds()
            process = subprocess.Popen(
                args.command,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                start_new_session=True,
                pass_fds=pass_fds,
            )
        except (OSError, ValueError) as exc:
            message = redact_artifact_bytes(
                f"managed command could not start: {exc}\n".encode("utf-8", errors="replace")
            )
            sys.stderr.buffer.write(message)
            stderr_log.write(message)
            combined_log.write(message)
            return 3

        if shutdown_status and not termination_forwarded and process.poll() is None:
            try:
                os.killpg(process.pid, signal.SIGTERM)
                termination_forwarded = True
            except OSError:
                pass

        assert process.stdout is not None
        assert process.stderr is not None
        lock = threading.Lock()
        capture_failed = threading.Event()
        terminal_prefixes = tuple(prefix.encode("utf-8") for prefix in args.terminal_prefix) if args.quiet else None

        def capture(source: BinaryIO, terminal: BinaryIO, own_log: BinaryIO) -> None:
            try:
                with source:
                    copy_stream(source, terminal, own_log, combined_log, lock, terminal_prefixes)
            except Exception:
                # A worker cannot report its exception via the child's exit status.
                capture_failed.set()

        stdout_thread = threading.Thread(
            target=capture,
            args=(process.stdout, sys.stdout.buffer, stdout_log),
            daemon=True,
        )
        stderr_thread = threading.Thread(
            target=capture,
            args=(process.stderr, sys.stderr.buffer, stderr_log),
            daemon=True,
        )
        stdout_thread.start()
        stderr_thread.start()

        while process.poll() is None:
            if capture_failed.is_set():
                begin_shutdown(3)
            if (
                shutdown_status
                and time.monotonic() - shutdown_at >= MANAGED_SHUTDOWN_GRACE_SECONDS
            ):
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except OSError:
                    pass
            try:
                process.wait(timeout=0.25)
            except subprocess.TimeoutExpired:
                continue

        stdout_thread.join(timeout=5)
        stderr_thread.join(timeout=5)
        incomplete = stdout_thread.is_alive() or stderr_thread.is_alive() or capture_failed.is_set()

    if incomplete:
        print("Managed command output is incomplete.", file=sys.stderr)
        return shutdown_status or 3
    return shutdown_status or int(process.returncode or 0)


if __name__ == "__main__":
    try:
        status = main()
    except OSError as exc:
        # File creation and the final buffered flush run on the main thread.
        print(f"Managed command output is incomplete ({exc.strerror}).", file=sys.stderr)
        status = 3
    raise SystemExit(status)
