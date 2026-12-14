"""Durable recovery and bounded device operations for the behavior bench.

The journal is private evidence. It records intent before any setting write and
restores only fields owned by this run. It never imports a complete backup.
"""
from __future__ import annotations

from concurrent.futures import Future
from copy import deepcopy
from errno import ENOPROTOOPT
import hashlib
import http.client
import io
import json
import os
from pathlib import Path
import re
import socket
import ssl
import sys
import tempfile
import threading
import time
import urllib.parse

from behavior_browser import canonical_display, normalize_base_url, split_profile_http_document, target_display

ENDPOINTS = {
    "backup": "/api/settings/backup", "display": "/api/display/settings",
    "quiet": "/api/quiet/settings", "audio": "/api/audio/settings",
    "obd": "/api/obd/config", "gps": "/api/gps/config",
    "slots": "/api/autopush/slots", "device": "/api/device/settings",
    "devices": "/api/v1/devices",
}
AUDIO_BOOLEANS = frozenset(("voiceDirectionEnabled", "announceBogeyCount", "muteVoiceIfVolZero",
    "announceSecondaryAlerts", "secondaryLaser", "secondaryKa", "secondaryK", "secondaryX",
    "alertVolumeFadeEnabled", "speedMuteEnabled", "speedMuteVoice", "stealthEnabled"))
AUDIO_RANGES = {"voiceAlertMode": (0, 3), "voiceVolume": (0, 100),
    "alertVolumeFadeDelaySec": (1, 10), "alertVolumeFadeVolume": (1, 9),
    "speedMuteThresholdMph": (5, 60), "speedMuteHysteresisMph": (1, 10), "speedMuteVolume": (0, 9)}


class Incomplete(RuntimeError):
    """A required observation or recovery could not be established."""


class BehaviorFailure(RuntimeError):
    """A complete observation contradicted the requested behavior."""


class DeviceHttpError(Incomplete):
    """Bounded HTTP rejection details suitable for the private run record."""

    REPORTED_ERRORS = frozenset(("Invalid JSON", "Profile already exists", "Profile storage busy; retry",
        "backup_snapshot_incomplete", "backup_snapshot_allocation_failed", "backup_snapshot_too_large",
        "backup_snapshot_serialization_failed"))

    def __init__(self, endpoint: str, status: int, payload: object):
        self.status = status
        self.profile_storage_busy = status == 409 and payload == {"error": "Profile storage busy; retry"}
        self.backup_snapshot_incomplete = (status == 503 and isinstance(payload, dict)
            and payload.get("success") is False and payload.get("retryable") is True and payload == {
                "error": "backup_snapshot_incomplete", "success": False, "retryable": True})
        self.payload = {}
        if isinstance(payload, dict):
            for key in ("success", "retryable"):
                if type(payload.get(key)) is bool:
                    self.payload[key] = payload[key]
            error = payload.get("error")
            if isinstance(error, str) and error in self.REPORTED_ERRORS:
                self.payload["error"] = error
        detail = json.dumps(self.payload, ensure_ascii=True, separators=(",", ":"))
        super().__init__(f"HTTP {status} {_http_route(urllib.parse.urlsplit(endpoint).path)}: {detail}")


class DeviceTransportError(Incomplete):
    """A request lacks a complete, admissible reply. A dispatched write may have applied."""

    def __init__(self, receipt: dict):
        super().__init__()
        self.receipt = receipt

    def __str__(self):
        row = self.receipt
        expected = "unknown" if row["expected_bytes"] is None else row["expected_bytes"]
        status = "unknown" if row["status"] is None else row["status"]
        write = f"; write transport {row['write_outcome']}" if row["write_outcome"] else ""
        evidence = "; HTTP transport receipt could not be recorded" if row.get("receipt_recording_failed") else ""
        outcome = row["outcome"].replace("_", " ")
        return (f"Device HTTP {row['method']} {row['route']}: {outcome} in {row['phase']} "
                f"(status {status}, {row['framing'] or 'unknown framing'}, "
                f"{row['received_bytes']}/{expected} body bytes, "
                f"{row['elapsed_ms']} ms elapsed, {row['timeout_ms']} ms deadline{write}{evidence})")


class DeviceReceiptError(Incomplete):
    """The HTTP result could not be recorded in its receipt log."""


def _http_route(path: str) -> str:
    return "/api/bench-peer-<nonce>" if path.startswith("/api/bench-peer-") else path


def atomic_json(path: Path, value: object) -> None:
    path = Path(path)
    if path.is_symlink():
        raise Incomplete("Refusing a linked recovery file")
    # A killed host may leave its temporary file behind. A unique sibling lets
    # recovery proceed without deleting another writer's unfinished evidence.
    fd, name = tempfile.mkstemp(prefix=path.name + ".", suffix=".tmp", dir=path.parent)
    temporary = Path(name)
    try:
        with os.fdopen(fd, "w") as stream:
            json.dump(value, stream, indent=2, sort_keys=True, allow_nan=False)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, path)
        directory = os.open(path.parent, os.O_RDONLY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)
    finally:
        temporary.unlink(missing_ok=True)


def digest(value: object) -> str:
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(",", ":"),
                                    allow_nan=False).encode()).hexdigest()


def validate_audio_patch(patch: object, baseline: dict) -> None:
    if (not isinstance(patch, dict) or not patch
            or not patch.keys() <= AUDIO_BOOLEANS | AUDIO_RANGES.keys()
            or not patch.keys() <= baseline.keys()):
        raise Incomplete("Unsupported audio recovery fields")
    for key, value in patch.items():
        valid = (type(value) is bool if key in AUDIO_BOOLEANS else
                 type(value) is int and AUDIO_RANGES[key][0] <= value <= AUDIO_RANGES[key][1])
        original = baseline[key]
        original_valid = (type(original) is bool if key in AUDIO_BOOLEANS else
                          type(original) is int and AUDIO_RANGES[key][0] <= original <= AUDIO_RANGES[key][1])
        if not valid or not original_valid:
            raise Incomplete("Invalid audio recovery value: " + key)


def validate_profile_document(value: object) -> None:
    from usb_profiles import canonical_name, validate_detector, validate_in_the_box
    if (not isinstance(value, dict) or value.get("schemaVersion") != 4
            or not canonical_name(value.get("name")) or not isinstance(value.get("description"), str)
            or not isinstance(value.get("settings"), dict)):
        raise Incomplete("Invalid complete profile document")
    raw = value["settings"].get("bytes")
    if (not isinstance(raw, list) or len(raw) != 6
            or any(type(item) is not int or not 0 <= item <= 255 for item in raw)):
        raise Incomplete("Invalid profile settings bytes")
    validate_detector(value.get("detector"), 4)
    validate_in_the_box(value.get("inTheBox"))


def differences(left, right, prefix="") -> list[str]:
    if type(left) is not type(right):
        return [prefix]
    if isinstance(left, dict):
        return [item for key in sorted(left.keys() | right.keys())
                for item in ([f"{prefix}.{key}".strip(".")] if key not in left or key not in right
                             else differences(left[key], right[key], f"{prefix}.{key}".strip(".")))]
    if isinstance(left, list):
        if len(left) != len(right):
            return [prefix + ".length"]
        return [item for index, (a, b) in enumerate(zip(left, right))
                for item in differences(a, b, f"{prefix}[{index}]")]
    return [] if left == right else [prefix]


def semantic_snapshot(snapshot: dict) -> dict:
    validate_snapshot(snapshot)
    result = deepcopy(snapshot)
    backup = result["backup"]
    for key in ("_timestamp", "timestamp"):
        backup.pop(key, None)
    backup["profiles"].sort(key=lambda row: row["name"])
    result["display"] = canonical_display(result["display"])
    # The transaction selects alternating NVS namespaces; their contents still
    # have to match. Catalog order is immaterial, but connected state is kept.
    result["device"]["nvsDiag"].pop("ns")
    result["devices"]["devices"].sort(key=lambda row: row["address"])
    return result


def validate_slots(slots: object) -> None:
    if (not isinstance(slots, dict) or type(slots.get("schemaVersion")) is not int
            or slots["schemaVersion"] != 4 or slots.get("detectorConfigurationOwner") != "profile"
            or type(slots.get("activeSlot")) is not int or slots["activeSlot"] not in range(3)
            or type(slots.get("enabled")) is not bool or not isinstance(slots.get("slots"), list)
            or len(slots["slots"]) != 3):
        raise Incomplete("Incomplete profile-owned slot snapshot")
    for row in slots["slots"]:
        if (not isinstance(row, dict) or not isinstance(row.get("profile"), str)
                or not isinstance(row.get("name"), str)
                or any(type(row.get(key)) is not bool for key in (
                    "volumeConfigured", "darkModeConfigured", "darkMode", "priorityArrowOnly"))
                or any(type(row.get(key)) is not int or not low <= row[key] <= high
                       for key, low, high in (("color", 1, 65535), ("volume", 0, 9),
                                              ("muteVolume", 0, 9), ("alertPersist", 0, 5)))):
            raise Incomplete("Invalid profile-owned slot configuration")


def validate_snapshot(snapshot: dict) -> None:
    if not isinstance(snapshot, dict) or set(snapshot) != set(ENDPOINTS):
        raise Incomplete("Incomplete configuration snapshot")
    for key in ENDPOINTS:
        if not isinstance(snapshot[key], dict) or not snapshot[key] or "error" in snapshot[key]:
            raise Incomplete("Incomplete configuration response: " + key)
    try:
        canonical_display(snapshot["display"])
        digest(snapshot)  # Reject non-JSON and non-finite values before journaling.
    except (TypeError, ValueError) as exc:
        raise Incomplete("Invalid configuration snapshot") from exc
    backup = snapshot["backup"]
    if (not isinstance(backup, dict) or backup.get("_type") != "v1simple_backup"
            or type(backup.get("_version")) is not int or not isinstance(backup.get("profiles"), list)):
        raise Incomplete("Unsupported complete backup response")
    names = [row.get("name") if isinstance(row, dict) else None for row in backup["profiles"]]
    if any(not isinstance(name, str) or not name for name in names) or len(set(names)) != len(names):
        raise Incomplete("Invalid backup profile catalog")
    validate_slots(snapshot["slots"])
    device = snapshot["device"]
    if (any(type(device.get(key)) is not str for key in ("ap_ssid", "ap_password", "proxy_name"))
            or any(type(device.get(key)) is not bool for key in (
                "isDefaultPassword", "proxy_ble", "alpEnabled", "alpDisableV1LaserOnPush"))
            or any(type(device.get(key)) is not int or device[key] < 0 for key in (
                "autoPowerOffMinutes", "apTimeoutMinutes", "alpAlertPersistSec"))):
        raise Incomplete("Incomplete device settings response")
    diag = device.get("nvsDiag")
    if (not isinstance(diag, dict) or not isinstance(diag.get("ns"), str) or not diag["ns"]
            or any(type(diag.get(key)) is not int for key in ("valid", "ver", "bright"))
            or any(type(diag.get(key)) is not bool for key in ("proxy", "autoPush", "healthy"))):
        raise Incomplete("Incomplete flash settings diagnostic")
    catalog = snapshot["devices"]
    rows = catalog.get("devices")
    if (not isinstance(rows, list) or type(catalog.get("count")) is not int or catalog["count"] != len(rows)
            or any(not isinstance(row, dict) or not isinstance(row.get("address"), str)
                   or not row["address"] or not isinstance(row.get("name"), str)
                   or type(row.get("defaultProfile")) is not int or row["defaultProfile"] not in range(4)
                   or type(row.get("connected")) is not bool for row in rows)):
        raise Incomplete("Incomplete known-device catalog")
    if len({row["address"] for row in rows}) != len(rows):
        raise Incomplete("Duplicate known-device identity")


def _remaining_http_time(deadline: float) -> float:
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        raise TimeoutError
    return remaining


class _DeadlineSocket(io.RawIOBase):
    """Give every operation of the stdlib HTTP parser the same absolute deadline."""

    def __init__(self, stream: socket.socket, deadline: float):
        super().__init__()
        self.stream, self.deadline = stream, deadline
        self.received, self.eof, self.sent = 0, False, False
        self.last_received = None

    def readable(self):
        return True

    def makefile(self, mode):
        return io.BufferedReader(self)

    def readinto(self, target):
        self.stream.settimeout(_remaining_http_time(self.deadline))
        size = self.stream.recv_into(target)
        self.received += size
        self.eof = size == 0
        if size:
            self.last_received = time.monotonic()
        return size

    def sendall(self, data):
        self.stream.settimeout(_remaining_http_time(self.deadline))
        self.sent = True  # A failed sendall does not tell us what the peer received.
        self.stream.sendall(data)

    def close(self):
        if not self.closed:
            try:
                self.stream.close()
            finally:
                super().close()


class HttpDevice:
    def __init__(self, base_url: str, *, timeout_s: float = 8):
        self.base_url = normalize_base_url(base_url)
        if not isinstance(timeout_s, (int, float)) or not 0 < timeout_s <= 60:
            raise ValueError("HTTP timeout must be between zero and 60 seconds")
        self.timeout_s = timeout_s
        origin = urllib.parse.urlsplit(self.base_url)
        self.host = origin.hostname
        self.https = origin.scheme == "https"
        self.port = origin.port if origin.port is not None else (443 if self.https else 80)
        self._dns = None
        self.record_transport = None

    def _resolve(self, deadline):
        args = (self.host, self.port, socket.AF_UNSPEC, socket.SOCK_STREAM)
        try:
            return socket.getaddrinfo(*args, flags=socket.AI_NUMERICHOST)
        except socket.gaierror as exc:
            if exc.errno != socket.EAI_NONAME:
                raise
        # The ordinary bench AP is a numeric address. A named origin still
        # uses the OS resolver, whose synchronous DNS call has no time budget.
        # Only resolution runs off-thread. An expired lookup cannot send a request.
        if self._dns is None or self._dns.done():
            pending = self._dns = Future()

            def lookup():
                try:
                    pending.set_result(socket.getaddrinfo(*args))
                except Exception as exc:
                    pending.set_exception(exc)

            threading.Thread(target=lookup, daemon=True).start()
        return self._dns.result(timeout=_remaining_http_time(deadline))

    def _connect(self, addresses, deadline):
        last = None
        for family, socktype, protocol, _, address in addresses:
            remaining = _remaining_http_time(deadline)
            stream = socket.socket(family, socktype, protocol)
            try:
                stream.settimeout(remaining)
                stream.connect(address)
                try:
                    stream.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                except OSError as exc:
                    if exc.errno != ENOPROTOOPT:
                        raise
            except OSError as exc:
                stream.close()
                last = exc
            else:
                return stream
        if last is not None:
            raise last
        raise OSError("No address returned by device resolver")

    def _exchange(self, method, endpoint, body, headers, timeout):
        started = time.monotonic()
        deadline = started + timeout
        receipt = {"method": method, "route": _http_route(urllib.parse.urlsplit(endpoint).path),
                   "phase": "resolve", "outcome": "interrupted", "status": None, "framing": None,
                   "expected_bytes": None, "received_bytes": 0, "wire_received_bytes": 0,
                   "last_response_progress_ms": None,
                   "timeout_ms": round(timeout * 1000, 2),
                   "write_outcome": "not_dispatched" if method == "POST" else None}
        connection = stream = wire = None

        def failure(outcome):
            receipt["outcome"] = outcome
            return DeviceTransportError(receipt)

        try:
            addresses = self._resolve(deadline)
            receipt["phase"] = "connect"
            stream = self._connect(addresses, deadline)
            connection = http.client.HTTPConnection(self.host, self.port)
            if self.https:
                receipt["phase"] = "tls"
                context = ssl.create_default_context()
                stream.settimeout(_remaining_http_time(deadline))
                stream = context.wrap_socket(stream, server_hostname=self.host)
                connection.default_port = 443
            wire = connection.sock = _DeadlineSocket(stream, deadline)

            receipt["phase"] = "request"
            # A direct socket, one dispatch, and no proxy or redirect handling.
            connection.request(method, endpoint, body=body, headers=headers)
            receipt["phase"] = "response_headers"
            with http.client.HTTPResponse(wire, method=method) as response:
                response.begin()
                status = receipt["status"] = response.status
                if wire.eof:
                    raise failure("short_response")
                lengths = response.headers.get_all("Content-Length", [])
                transfers = response.headers.get_all("Transfer-Encoding", [])
                if (response.headers.defects or len(lengths) > 1
                        or transfers and (lengths or not response.chunked or len(transfers) != 1)):
                    raise failure("framing_error")
                if lengths:
                    if not re.fullmatch(r"[0-9]{1,20}", lengths[0].strip()):
                        raise failure("framing_error")
                    receipt["framing"] = "content_length"
                    receipt["expected_bytes"] = int(lengths[0])
                else:
                    receipt["framing"] = "chunked" if transfers else "connection_close"
                if 300 <= status < 400 and response.headers.get("Location"):
                    raise failure("redirect_refused")

                receipt["phase"] = "response_body"
                limit = 524288 if 200 <= status < 300 else 2048
                expected = receipt["expected_bytes"]
                if expected is not None and expected > limit:
                    raise failure("response_too_large")
                raw = bytearray()
                while part := response.read1(min(65536, limit + 1 - len(raw))):
                    raw.extend(part)
                    receipt["received_bytes"] = len(raw)
                    if len(raw) > limit:
                        raise failure("response_too_large")
                if (expected is not None and len(raw) != expected) or (response.chunked and wire.eof):
                    raise failure("short_response")

            receipt["phase"] = "decode"
            _remaining_http_time(deadline)
            try:
                value = json.loads(raw)
            except (ValueError, RecursionError):
                if 200 <= status < 300:
                    raise failure("malformed_json") from None
                # An HTTP rejection (including the peer check) may use plain text.
                value = None
            _remaining_http_time(deadline)
            if method == "POST":
                receipt["write_outcome"] = "response_received"
            if status != 200 or not isinstance(value, dict) or "error" in value or value.get("success") is False:
                receipt["outcome"] = "rejected"
                raise DeviceHttpError(endpoint, status, value)
            receipt["outcome"] = "complete"
            return value
        except TimeoutError:
            reading_headers = receipt["phase"] == "response_headers"
            progressed = (wire is not None and reading_headers and wire.received) or receipt["received_bytes"]
            raise failure("slow_progress" if progressed else "stalled") from None
        except (http.client.IncompleteRead, http.client.RemoteDisconnected):
            raise failure("short_response") from None
        except http.client.HTTPException:
            raise failure("framing_error") from None
        except OSError:
            raise failure("transport_error") from None
        finally:
            if connection is not None:
                connection.close()
            if stream is not None:
                stream.close()
            if wire is not None:
                receipt["wire_received_bytes"] = wire.received
                if wire.last_received is not None:
                    receipt["last_response_progress_ms"] = round((wire.last_received - started) * 1000, 2)
                if wire.sent and receipt["write_outcome"] == "not_dispatched":
                    receipt["write_outcome"] = "ambiguous"
            receipt["elapsed_ms"] = round((time.monotonic() - started) * 1000, 2)
            if self.record_transport is not None:
                primary = sys.exception()
                try:
                    self.record_transport(dict(receipt))
                except Exception:
                    if isinstance(primary, DeviceTransportError) and primary.receipt is receipt:
                        receipt["receipt_recording_failed"] = True
                    else:
                        raise DeviceReceiptError(f"Could not record HTTP transport receipt for "
                                                 f"{method} {receipt['route']}") from None

    def request(self, endpoint: str, fields: dict | None = None, *, timeout_s: float | None = None) -> dict:
        if not isinstance(endpoint, str):
            raise ValueError("Invalid device API path")
        parsed = urllib.parse.urlsplit(endpoint)
        if not re.fullmatch(r"/api/[a-zA-Z0-9/_-]+", parsed.path) or parsed.scheme or parsed.netloc or parsed.fragment:
            raise ValueError("Invalid device API path")
        if endpoint != parsed.path:
            from usb_profiles import canonical_name
            try:
                pairs = urllib.parse.parse_qsl(parsed.query, strict_parsing=True, keep_blank_values=True,
                                              errors="strict", max_num_fields=1)
            except (ValueError, UnicodeError) as exc:
                raise ValueError("Invalid device API query") from exc
            if (fields is not None or parsed.path != "/api/v1/profile" or len(pairs) != 1
                    or pairs[0][0] != "name" or not canonical_name(pairs[0][1])
                    or endpoint != parsed.path + "?" + urllib.parse.urlencode(pairs)):
                raise ValueError("Invalid device API query")
        timeout = self.timeout_s if timeout_s is None else min(timeout_s, self.timeout_s)
        if not 0 < timeout <= 60:
            raise ValueError("Invalid remaining HTTP read budget")
        headers = {"Cache-Control": "no-store", "Connection": "close"}
        body = None
        if fields is not None:
            headers["X-V1Simple-Request"] = "maintenance-ui"
            if endpoint == "/api/v1/profile/delete":
                from usb_profiles import canonical_name
                if not isinstance(fields, dict) or set(fields) != {"name"} or not canonical_name(fields["name"]):
                    raise ValueError("Profile deletion requires one canonical name")
            if endpoint in ("/api/v1/profile/delete", "/api/settings/restore"):
                headers["Content-Type"] = "application/json"
                body = json.dumps(fields, ensure_ascii=False, separators=(",", ":"), allow_nan=False).encode()
            else:
                headers["Content-Type"] = "application/x-www-form-urlencoded"
                body = urllib.parse.urlencode({k: str(v).lower() if type(v) is bool else str(v)
                                              for k, v in fields.items()}).encode()
        return self._exchange("POST" if fields is not None else "GET", endpoint, body, headers, timeout)

    def snapshot(self, *, timeout_s: float = 30) -> dict:
        """One bounded complete read; poll only the explicit backup-not-ready GET."""
        if type(timeout_s) not in (int, float) or not 0 < timeout_s <= 60:
            raise ValueError("Invalid snapshot read budget")
        deadline, value = time.monotonic() + timeout_s, {}
        for key, endpoint in ENDPOINTS.items():
            while True:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise Incomplete("Configuration snapshot deadline exceeded")
                try:
                    value[key] = self.request(endpoint, timeout_s=remaining)
                except DeviceHttpError as exc:
                    if key != "backup" or not exc.backup_snapshot_incomplete:
                        raise
                    remaining = deadline - time.monotonic()
                    if remaining > 0:
                        time.sleep(min(.25, remaining))
                    continue
                if time.monotonic() >= deadline:
                    raise Incomplete("Configuration snapshot response exceeded the read deadline")
                break
        validate_snapshot(value)
        if time.monotonic() >= deadline:
            raise Incomplete("Configuration snapshot validation exceeded the read deadline")
        return value

    def display(self, *, timeout_s: float | None = None) -> dict:
        return canonical_display(self.request(ENDPOINTS["display"], timeout_s=timeout_s))

    def wait_profile_readable(self, name: str, timeout_s: float = 30) -> dict:
        """Poll only an explicitly busy profile GET; never retry a mutation."""
        from usb_profiles import (ProfileError, canonical_name, validate_detector,
                                  validate_in_the_box)
        if not canonical_name(name) or type(timeout_s) not in (int, float) or not 0 < timeout_s <= 60:
            raise ValueError("Invalid profile readiness request")
        endpoint = "/api/v1/profile?" + urllib.parse.urlencode({"name": name})
        deadline = time.monotonic() + timeout_s
        last = None
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                detail = f": {last}" if last is not None else ""
                raise Incomplete("Profile readiness deadline exceeded" + detail)
            try:
                value = self.request(endpoint, timeout_s=remaining)
            except DeviceHttpError as exc:
                if not exc.profile_storage_busy:
                    raise
                last = exc
                remaining = deadline - time.monotonic()
                if remaining > 0:
                    time.sleep(min(.25, remaining))
                continue
            # The deadline is fixed, including the successful read. A delayed
            # response must not authorize an overdue write.
            if time.monotonic() >= deadline:
                raise Incomplete("Profile readiness response exceeded the read budget")
            try:
                value, _ = split_profile_http_document(value)
            except ValueError as exc:
                raise Incomplete("Invalid profile readiness response") from exc
            if (type(value.get("schemaVersion")) is not int or value["schemaVersion"] != 4
                    or value.get("name") != name or not isinstance(value.get("description"), str)
                    or not isinstance(value.get("settings"), dict)):
                raise Incomplete("Incomplete or mismatched profile readiness response")
            raw = value["settings"].get("bytes")
            if (not isinstance(raw, list) or len(raw) != 6
                    or any(type(item) is not int or not 0 <= item <= 255 for item in raw)):
                raise Incomplete("Incomplete profile readiness settings")
            try:
                validate_detector(value.get("detector"), 4)
                validate_in_the_box(value.get("inTheBox"))
            except (ProfileError, KeyError, TypeError, ValueError) as exc:
                raise Incomplete("Invalid profile readiness schema") from exc
            return value

    def persistence(self, slot: int, expected_before: dict, value: int, *,
                    evidence_path: Path | None = None, timeout_s: float = 30) -> None:
        """Retry only an explicit busy rejection whose complete state is unchanged.

        Lost/ambiguous responses never authorize another POST. All writes,
        independent readbacks and busy-preservation witnesses are retained.
        """
        validate_persistence_intent({"slot": slot, "value": value})
        validate_slots(expected_before)
        if type(timeout_s) not in (int, float) or not 0 < timeout_s <= 60:
            raise ValueError("Invalid persistence write budget")
        deadline = time.monotonic() + timeout_s
        evidence = {"policy": "busy_preserving_retry_v1", "slot": slot, "value": value,
                    "before": deepcopy(expected_before), "attempts": []}

        def retain():
            if evidence_path is not None:
                atomic_json(evidence_path, evidence)

        def remaining():
            budget = deadline - time.monotonic()
            if budget <= 0:
                raise Incomplete("Persistence write/readback budget exhausted")
            return budget

        profile = expected_before["slots"][slot]["profile"]
        original_profile = self.wait_profile_readable(profile, remaining()) if profile else None
        evidence["profile_before"] = original_profile
        current = self.request(ENDPOINTS["slots"], timeout_s=remaining())
        validate_slots(current)
        if current != expected_before:
            raise Incomplete("Slot configuration changed before the requested write")
        row = current["slots"][slot]
        fields = {"slot": slot, "profile": row["profile"], "alertPersist": value}
        if not row["profile"]:
            fields["clearProfile"] = True
        expected = deepcopy(current)
        expected["slots"][slot]["alertPersist"] = value
        for index in range(3):
            remaining()
            attempt = {"index": index + 1, "fields": deepcopy(fields),
                       "started_ns": time.monotonic_ns(), "response": "UNKNOWN"}
            evidence["attempts"].append(attempt)
            retain()
            error = None
            try:
                reply = self.request("/api/autopush/slot", fields, timeout_s=remaining())
                attempt["response"] = {"status": "accepted", "body": reply}
            except Exception as exc:
                error = exc
                attempt["response"] = {"status": "uncertain", "error": str(exc)}
                if isinstance(exc, DeviceHttpError):
                    attempt["response"].update(status="busy" if exc.profile_storage_busy else "rejected",
                                               http_status=exc.status, payload=exc.payload)
            retain()
            try:
                actual = self.request(ENDPOINTS["slots"], timeout_s=remaining())
                validate_slots(actual)
            except Exception as exc:
                detail = f"; write response: {error}" if error is not None else ""
                raise Incomplete("Persistence readback unavailable" + detail) from exc
            attempt["readback"] = actual
            attempt["finished_ns"] = time.monotonic_ns()
            retain()
            remaining()
            busy = isinstance(error, DeviceHttpError) and error.profile_storage_busy
            if busy:
                if actual != current:
                    attempt["preservation"] = "FAIL"
                    retain()
                    raise BehaviorFailure("Busy persistence rejection changed slot configuration")
                if profile:
                    observed_profile = self.wait_profile_readable(profile, remaining())
                    attempt["profile_readback"] = observed_profile
                    if observed_profile != original_profile:
                        attempt["preservation"] = "FAIL"
                        retain()
                        raise BehaviorFailure("Busy persistence rejection changed the assigned profile")
                attempt["preservation"] = "PASS"
                retain()
                if index == 2:
                    raise Incomplete("Persistence busy refusals preserved state; save recovery remains untested")
                # Yield only after a proven refusal. Recheck all owned state
                # after the wait before another mutation is authorized.
                time.sleep(min(.25, remaining()))
                current = self.request(ENDPOINTS["slots"], timeout_s=remaining())
                validate_slots(current)
                if current != expected_before:
                    raise Incomplete("Slot configuration changed before the busy retry")
                if profile and self.wait_profile_readable(profile, remaining()) != original_profile:
                    raise Incomplete("Assigned profile changed before the busy retry")
                continue
            if isinstance(error, DeviceHttpError):
                raise Incomplete("Persistence request was rejected: " + str(error)) from error
            if isinstance(error, DeviceReceiptError):
                raise error
            if isinstance(error, DeviceTransportError):
                if error.receipt.get("receipt_recording_failed"):
                    raise error
                if error.receipt["write_outcome"] == "not_dispatched":
                    raise Incomplete("Persistence request was not dispatched: " + str(error)) from error
            if error is not None and (actual != expected or expected == current):
                raise Incomplete("Persistence write outcome could not be confirmed: " + str(error)) from error
            if actual != expected:
                raise BehaviorFailure("Saved persistence did not match authoritative readback")
            evidence["result"] = "PASS"
            retain()
            return

    def preview_start(self) -> tuple[int, int]:
        self.request("/api/display/preview/clear", {})
        before = time.monotonic_ns()
        value = self.request("/api/display/preview", {})
        after = time.monotonic_ns()
        if value.get("active") is not True:
            raise Incomplete("A fresh preview was not acknowledged")
        return before, after


class RecoveryJournal:
    def __init__(self, path: Path, value: dict):
        self.path, self.value = Path(path), value

    @classmethod
    def create(cls, directory: Path, identity: dict, baseline: dict, profiles: dict, usb_identity,
               *, connection: dict | None = None, profile_documents: dict | None = None,
               raw_profiles: bytes | None = None) -> "RecoveryJournal":
        protected = {"baseline": baseline, "profiles": profiles}
        if profile_documents is not None:
            protected["profile_documents"] = profile_documents
        if raw_profiles is not None:
            protected["usb_profiles_sha256"] = hashlib.sha256(raw_profiles).hexdigest()
        value = deepcopy({"schema": 1, "identity": identity, "usb_identity": usb_identity,
                 **protected, "baseline_digest": digest(protected),
                 "display_intents": [], "persistence_intents": [],
                 "restoration": "not_needed", "stage": "backed_up"})
        if connection is not None:
            value["connection"] = deepcopy(connection)
        validate_journal(value)
        path = Path(directory) / "recovery.json"
        if path.exists():
            raise Incomplete("Recovery journal already exists")
        atomic_json(path, value)
        return cls(path, value)

    @classmethod
    def load(cls, directory: Path) -> "RecoveryJournal":
        path = Path(directory) / "recovery.json"
        if path.is_symlink():
            raise Incomplete("Refusing a linked recovery journal")
        if path.stat().st_size > 4 * 1024 * 1024:
            raise Incomplete("Recovery journal exceeds read bound")
        try:
            value = json.loads(path.read_text())
        except (ValueError, UnicodeError) as exc:
            raise Incomplete("Unreadable recovery journal") from exc
        validate_journal(value)
        return cls(path, value)

    def save(self, **updates) -> None:
        candidate = deepcopy({**self.value, **updates})
        validate_journal(candidate)
        atomic_json(self.path, candidate)
        self.value = candidate

    def display_intent(self, patch: dict) -> None:
        target_display(self.value["baseline"]["display"], patch)
        self.save(display_intents=[*self.value["display_intents"], deepcopy(patch)],
                  restoration="required", stage="display_write_pending")

    def persistence_intent(self, slot: int, value: int) -> None:
        intent = {"slot": slot, "value": value}
        validate_persistence_intent(intent)
        self.save(persistence_intents=[*self.value["persistence_intents"], intent],
                  restoration="required", stage="persistence_write_pending")

    def _display_owned_values(self, current: dict, keys) -> dict:
        validate_journal(self.value)
        current = canonical_display(current)
        original = canonical_display(self.value["baseline"]["display"])
        allowed = {key: [original[key]] for key in keys}
        for intent in self.value["display_intents"]:
            for key, value in intent.items():
                if key in allowed:
                    allowed[key].append(value)
        for key, values in allowed.items():
            if current[key] not in values:
                raise Incomplete("A tested display field has an unowned value; refusing overwrite")
        return original

    def validate_display_change(self, current: dict, patch: dict) -> None:
        """Refuse a newer value before first ownership is recorded for a field."""
        target_display(current, patch)
        self._display_owned_values(current, patch.keys())

    def display_restore_patch(self, current: dict) -> dict:
        validate_journal(self.value)
        keys = {key for intent in self.value["display_intents"] for key in intent}
        original = self._display_owned_values(current, keys)
        return {key: original[key] for key in keys if current[key] != original[key]}

    def _persistence_owned_values(self, current: dict, slots) -> dict:
        validate_journal(self.value)
        validate_slots(current)
        baseline = self.value["baseline"]["slots"]
        if (current.get("activeSlot") != baseline["activeSlot"]
                or current.get("enabled") not in [baseline["enabled"], *self.value.get("autopush_intents", [])]
                or len(current.get("slots", [])) != 3):
            raise Incomplete("Slot identity changed during the test")
        allowed = {slot: [baseline["slots"][slot]["alertPersist"]] for slot in slots}
        for intent in self.value["persistence_intents"]:
            slot = intent["slot"]
            if slot in allowed:
                allowed[slot].append(intent["value"])
        for slot, values in allowed.items():
            if current["slots"][slot]["profile"] != baseline["slots"][slot]["profile"]:
                raise Incomplete("Profile assignment changed; refusing restoration write")
            if current["slots"][slot]["alertPersist"] not in values:
                raise Incomplete("Persistence has an unowned value; refusing overwrite")
        return baseline

    def validate_persistence_change(self, current: dict, slot: int) -> None:
        validate_persistence_intent({"slot": slot, "value": 0})
        self._persistence_owned_values(current, [slot])

    def persistence_restore(self, current: dict) -> list[tuple[int, int]]:
        validate_journal(self.value)
        slots = sorted({intent["slot"] for intent in self.value["persistence_intents"]})
        baseline = self._persistence_owned_values(current, slots)
        return [(slot, baseline["slots"][slot]["alertPersist"]) for slot in slots
                if current["slots"][slot]["alertPersist"] != baseline["slots"][slot]["alertPersist"]]

    def audio_restore_patch(self, current: dict) -> dict:
        validate_journal(self.value)
        original = self.value["baseline"]["audio"]
        intents = self.value.get("audio_intents", [])
        keys = {key for patch in intents for key in patch}
        for key in keys:
            allowed = [original[key], *(patch[key] for patch in intents if key in patch)]
            if key not in current or type(current[key]) is not type(original[key]) or current[key] not in allowed:
                raise Incomplete("An audio field has an unowned value; refusing overwrite")
        return {key: original[key] for key in keys if current[key] != original[key]}

    def audio_intent(self, current: dict, patch: dict) -> None:
        original = self.value["baseline"]["audio"]
        validate_audio_patch(patch, original)
        self.audio_restore_patch(current)
        owned = {key for prior in self.value.get("audio_intents", []) for key in prior}
        if any(current.get(key) != original[key] or type(current.get(key)) is not type(original[key])
               for key in patch.keys() - owned):
            raise Incomplete("A new audio field changed before ownership was recorded")
        self.save(audio_intents=[*self.value.get("audio_intents", []), deepcopy(patch)],
                  restoration="required", stage="audio_write_pending")

    def autopush_restore(self, current: dict) -> dict:
        validate_journal(self.value)
        validate_slots(current)
        original = self.value["baseline"]["slots"]
        # Persistence is separately owned; every other slot field must remain exact.
        comparable = deepcopy(current)
        comparable["enabled"] = original["enabled"]
        for index, row in enumerate(comparable["slots"]):
            row["alertPersist"] = original["slots"][index]["alertPersist"]
        if comparable != original:
            raise Incomplete("Slot identity changed before AutoPush restoration")
        intents = self.value.get("autopush_intents", [])
        if current["enabled"] not in [original["enabled"], *intents]:
            raise Incomplete("AutoPush has an unowned value")
        if intents and current["enabled"] != original["enabled"]:
            return {"slot": original["activeSlot"], "enable": original["enabled"]}
        return {}

    def autopush_intent(self, current: dict, enabled: bool) -> None:
        if type(enabled) is not bool:
            raise Incomplete("Invalid AutoPush intent")
        self.autopush_restore(current)
        self.save(autopush_intents=[*self.value.get("autopush_intents", []), enabled],
                  restoration="required", stage="autopush_write_pending")

    def profile_intent(self, action: str, before: dict | None, after: dict | None) -> None:
        intent = {"action": action, "before": deepcopy(before), "after": deepcopy(after)}
        self.save(profile_intents=[*self.value.get("profile_intents", []), intent],
                  restoration="required", stage="profile_write_pending")

    def owned_profile(self, documents: dict, slots: dict) -> str | None:
        """Return only a positively owned temporary document eligible for deletion."""
        validate_journal(self.value)
        intents = self.value.get("profile_intents", [])
        if not intents:
            return None
        validate_slots(slots)
        name = intents[0]["after"]["name"]
        if any(row["profile"].lower() == name.lower() for row in slots["slots"]):
            raise Incomplete("Temporary profile acquired a slot reference; refusing deletion")
        if name not in documents:
            if any(key.lower() == name.lower() for key in documents):
                raise Incomplete("Temporary profile name changed; refusing deletion")
            return None
        allowed = [row[key] for row in intents for key in ("before", "after") if row[key] is not None]
        if documents[name] not in allowed:
            raise Incomplete("Temporary profile has unowned content; refusing deletion")
        return name

    def admit_replay_target(self, capture: dict, normal_boot: int) -> None:
        provenance = capture.get("provenance", {})
        address = capture.get("address")
        if (capture.get("available") is not True or provenance.get("capturedBootId") != normal_boot
                or provenance.get("captureTimedOut") is not False
                or type(provenance.get("sessionGeneration")) is not int or provenance["sessionGeneration"] <= 0
                or not isinstance(address, str) or not re.fullmatch(r"[0-9A-F]{2}(?::[0-9A-F]{2}){5}", address)):
            raise Incomplete("Replay target lacks a fresh complete detector capture")
        if "replay_target" in self.value and self.value["replay_target"]["address"] != address:
            raise Incomplete("Controlled replay target identity changed")
        self.save(replay_target={"address": address, "captured_boot": normal_boot,
                                "session_generation": provenance["sessionGeneration"]})

    def restoration_differences(self, current: dict) -> tuple[list[str], dict | None]:
        """Keep expected runtime identity metadata explicit, never hide unrelated drift."""
        original = self.value["baseline"]
        expected = deepcopy(original)
        metadata = None
        if "replay_target" in self.value:
            address = self.value["replay_target"]["address"]
            observed = current["backup"].get("lastV1Address")
            prior = original["backup"].get("lastV1Address")
            if observed == address and observed != prior:
                expected["backup"]["lastV1Address"] = address
                metadata = {"original": prior, "observed": observed,
                            "disposition": "last-connected identity from the admitted controlled replay"}
        return differences(semantic_snapshot(expected), semantic_snapshot(current)), metadata

    def usb_differences(self, raw: bytes, profiles: dict) -> list[str]:
        from usb_profiles import same_bundle
        if not same_bundle(self.value["profiles"], profiles):
            return ["usb_profiles"]
        expected = self.value.get("usb_profiles_sha256")
        return ["usb_profile_bytes"] if expected and hashlib.sha256(raw).hexdigest() != expected else []


def validate_persistence_intent(intent: object) -> None:
    if (not isinstance(intent, dict) or set(intent) != {"slot", "value"}
            or type(intent["slot"]) is not int or intent["slot"] not in range(3)
            or type(intent["value"]) is not int or intent["value"] not in range(6)):
        raise Incomplete("Invalid persistence intent")


def validate_firmware_identity(value: object) -> None:
    if not isinstance(value, dict) or any(
            type(value.get(key)) is not str or not re.fullmatch(r"[0-9a-fA-F]{7,64}", value[key])
            for key in ("git", "image")):
        raise Incomplete("Invalid pinned firmware identity")


def validate_journal(value: object) -> None:
    if (not isinstance(value, dict) or type(value.get("schema")) is not int or value["schema"] != 1
            or not {"identity", "usb_identity", "baseline", "profiles", "baseline_digest",
                    "display_intents", "persistence_intents", "restoration", "stage"} <= value.keys()):
        raise Incomplete("Unsupported or incomplete recovery journal")
    if "connection" in value:
        connection = value["connection"]
        if (not isinstance(connection, dict) or set(connection) != {"base_url", "ssid"}
                or not isinstance(connection["base_url"], str)
                or not isinstance(connection["ssid"], str) or not connection["ssid"]
                or len(connection["ssid"].encode("utf-8")) > 32):
            raise Incomplete("Invalid saved maintenance connection")
        try:
            if normalize_base_url(connection["base_url"]) != connection["base_url"]:
                raise ValueError("non-canonical origin")
        except ValueError as exc:
            raise Incomplete("Invalid saved maintenance origin") from exc
    validate_firmware_identity(value["identity"])
    if value["identity"].get("mode") not in ("normal", "maintenance"):
        raise Incomplete("Invalid original DUT mode")
    usb_identity = value["usb_identity"]
    if (not isinstance(usb_identity, (list, tuple)) or len(usb_identity) != 4
            or usb_identity[0] not in ("serial_number", "location", "device")
            or not isinstance(usb_identity[1], str) or not usb_identity[1]
            or any(type(item) is not int or not 0 <= item <= 65535 for item in usb_identity[2:])):
        raise Incomplete("Missing physical USB identity")
    validate_snapshot(value["baseline"])
    from usb_profiles import ProfileError, validate_bundle
    try:
        validate_bundle(value["profiles"])
    except (ProfileError, TypeError, ValueError, KeyError) as exc:
        raise Incomplete("Invalid complete USB profile backup") from exc
    protected = {"baseline": value["baseline"], "profiles": value["profiles"]}
    if "usb_profiles_sha256" in value:
        checksum = value["usb_profiles_sha256"]
        if not isinstance(checksum, str) or not re.fullmatch(r"[0-9a-f]{64}", checksum):
            raise Incomplete("Invalid original USB export checksum")
        protected["usb_profiles_sha256"] = checksum
    if "profile_documents" in value:
        documents = value["profile_documents"]
        if (not isinstance(documents, dict)
                or set(documents) != {row["name"] for row in value["baseline"]["backup"]["profiles"]}
                or set(documents) != {row["name"] for row in value["profiles"]["profiles"]}):
            raise Incomplete("Incomplete original profile documents")
        for name, document in documents.items():
            validate_profile_document(document)
            if document["name"] != name:
                raise Incomplete("Original profile document identity mismatch")
        protected["profile_documents"] = documents
    if digest(protected) != value["baseline_digest"]:
        raise Incomplete("Recovery baseline integrity mismatch")
    if not isinstance(value["display_intents"], list) or not isinstance(value["persistence_intents"], list):
        raise Incomplete("Invalid recovery intent lists")
    for patch in value["display_intents"]:
        try:
            target_display(value["baseline"]["display"], patch)
        except (TypeError, ValueError) as exc:
            raise Incomplete("Invalid display recovery intent") from exc
    for intent in value["persistence_intents"]:
        validate_persistence_intent(intent)
    for key in ("audio_intents", "autopush_intents", "profile_intents"):
        if key in value and not isinstance(value[key], list):
            raise Incomplete("Invalid recovery intent list: " + key)
    for patch in value.get("audio_intents", []):
        validate_audio_patch(patch, value["baseline"]["audio"])
    if any(type(enabled) is not bool for enabled in value.get("autopush_intents", [])):
        raise Incomplete("Invalid AutoPush recovery intent")
    previous, name = None, None
    for index, intent in enumerate(value.get("profile_intents", [])):
        if (not isinstance(intent, dict) or set(intent) != {"action", "before", "after"}
                or intent["action"] not in ("create", "edit", "delete")):
            raise Incomplete("Invalid temporary profile intent")
        before, after, action = intent["before"], intent["after"], intent["action"]
        if "profile_documents" not in value:
            raise Incomplete("Complete original documents are required before profile writes")
        for document in (before, after):
            if document is not None:
                validate_profile_document(document)
        if index == 0:
            if action != "create" or before is not None or after is None:
                raise Incomplete("Temporary profile must begin with create-only intent")
            name = after["name"]
            if name.lower() in {key.lower() for key in value["profile_documents"]}:
                raise Incomplete("An original profile cannot become temporary test data")
        elif action == "create" or (action == "edit" and before != previous):
            raise Incomplete("Temporary profile intent does not follow its prior exact document")
        elif action == "delete":
            known = [row[key] for row in value["profile_intents"][:index]
                     for key in ("before", "after") if row[key] is not None]
            if before not in known or previous is None:
                raise Incomplete("Temporary deletion lacks exact owned content")
        if (action == "edit" and (before is None or after is None)
                or action == "delete" and (before is None or after is not None)
                or any(document is not None and document["name"] != name for document in (before, after))):
            raise Incomplete("Temporary profile identity or transition changed")
        previous = after
    if "replay_target" in value:
        target = value["replay_target"]
        if (not isinstance(target, dict) or set(target) != {"address", "captured_boot", "session_generation"}
                or not isinstance(target["address"], str)
                or not re.fullmatch(r"[0-9A-F]{2}(?::[0-9A-F]{2}){5}", target["address"])
                or any(type(target[key]) is not int or target[key] <= 0
                       for key in ("captured_boot", "session_generation"))):
            raise Incomplete("Invalid admitted replay target")
    if (value["restoration"] not in ("not_needed", "required", "verified", "unverified")
            or not isinstance(value["stage"], str) or not value["stage"]):
        raise Incomplete("Invalid recovery stage")


def verify_identity(actual: dict, expected: dict) -> None:
    validate_firmware_identity(actual)
    validate_firmware_identity(expected)
    if any(actual.get(key) != expected.get(key) for key in ("git", "image")):
        raise Incomplete("DUT firmware identity does not match the pinned candidate")


def result_status(checks: list[dict], *, completed: bool, restoration: str, error: str | None = None) -> str:
    if any(row.get("result") == "FAIL" for row in checks):
        return "FAIL"
    if not completed or restoration != "verified" or error or not checks:
        return "INCOMPLETE"
    return "PASS" if all(row.get("result") == "PASS" for row in checks) else "INCOMPLETE"
