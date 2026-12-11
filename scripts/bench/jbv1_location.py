"""Stationary Android location for JBV1 qualification, held inside the bench lease."""

from contextlib import ExitStack, contextmanager
from contextvars import ContextVar
import re
from threading import Event, Thread
import time

from behavior_state import Incomplete

# I-95 northbound between exits 335 and 337. FDOT road 72280000, speed feature 341.
# The coordinate is on OpenStreetMap way 1103853222, between mapped lane vertices.
LATITUDE = 30.153500
LONGITUDE = -81.547919
GPS_FIXTURE = {"road": "I-95 northbound, Jacksonville FL", "latitude": LATITUDE,
               "longitude": LONGITUDE, "posted_limit_mph": 65, "motion": "stationary"}
PERMISSION = ("com.android.shell", "android:mock_location")
FIXED_STATIONARY = ContextVar("jbv1_fixed_stationary_location", default=False)
_SHARED_LOCATION = ContextVar("jbv1_shared_location", default=None)


def provider_block(dump, name):
    match = re.search(rf"(?m)^( +){name} provider( \[mock\])?:\s*\n((?:\1 +[^\n]*\n?)*)", dump)
    if not match:
        raise Incomplete(f"Android {name} provider state unavailable")
    return bool(match[2]), match[3]


def permission_mode(output):
    prefix = "Default mode" if "No operations." in output else "(?:android:)?mock_location"
    match = re.search(rf"(?im)^\s*{prefix}:\s*(allow|ignore|deny|default|foreground)\b", output)
    if not match:
        raise Incomplete("Cannot establish the original Android mock-location permission")
    return match[1].lower()


@contextmanager
def _location_fixture(device):
    def shell(*args):
        return device._text(["shell", *args])

    def providers(*args):
        shell("cmd", "location", "providers", *args)

    def permission(mode):
        shell("cmd", "appops", "set", *PERMISSION, mode)

    names = ("network", "fused", "gps")

    def refresh():
        for name in names:
            providers("set-test-provider-location", name, "--location", f"{LATITUDE},{LONGITUDE}", "--accuracy", "3")

    def verify():
        dump = shell("dumpsys", "location")
        for name in names:
            mocked, body = provider_block(dump, name)
            point = re.search(rf"last location=Location\[{name} ([-.\d]+),\s*([-.\d]+)\b", body)
            if (not mocked or not point or abs(float(point[1]) - LATITUDE) > .00001
                    or abs(float(point[2]) - LONGITUDE) > .00001):
                raise Incomplete(f"Android {name} did not report the Jacksonville fix")

    original = shell("dumpsys", "location")
    if any(provider_block(original, name)[0] for name in names):
        raise Incomplete("Android already has a mock provider on a required location source")
    mode = permission_mode(shell("cmd", "appops", "get", *PERMISSION))
    stopped = Event()
    errors = []

    def verify_restored():
        restored = shell("dumpsys", "location")
        if (any(provider_block(restored, name)[0] for name in names)
                or permission_mode(shell("cmd", "appops", "get", *PERMISSION)) != mode):
            raise Incomplete("Android location provider restoration incomplete")

    def maintain():
        while not stopped.wait(1):
            try:
                refresh()
            except RuntimeError as exc:
                errors.append(exc)
                return

    with ExitStack() as cleanup:
        cleanup.callback(verify_restored)
        if mode != "allow":
            cleanup.callback(permission, mode)
            permission("allow")
        for name in names:
            providers("add-test-provider", name)
            cleanup.callback(providers, "remove-test-provider", name)
            providers("set-test-provider-enabled", name, "true")
        refresh()
        deadline = time.monotonic() + 5
        while True:
            try:
                verify()
                break
            except Incomplete:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(.2)
        worker = Thread(target=maintain, name="jbv1-location", daemon=True)
        worker.start()
        cleanup.callback(FIXED_STATIONARY.reset, FIXED_STATIONARY.set(True))
        def check():
            if errors:
                raise Incomplete("Android stopped receiving fresh Jacksonville fixes") from errors[0]
            verify()

        try:
            yield check
        finally:
            stopped.set()
            worker.join()
            check()


@contextmanager
def shared_jbv1_location(device):
    """Own one location fixture across sequential, independently graded recipes.

    Each child still verifies its current device boot and fresh location. This
    shares fixture setup only. App sessions, source models and observations
    remain owned by their individual recipes.
    """
    if _SHARED_LOCATION.get() is not None:
        raise Incomplete("Shared Android location already has an owner")
    identity = (device.serial, device.adb)
    if not all(isinstance(value, str) and value for value in identity):
        raise Incomplete("Shared Android location requires an explicit device identity")
    boot = device._boot_id()
    with _location_fixture(device) as verify:
        def check():
            if device._boot_id() != boot:
                raise Incomplete("Android reboot retired the shared location fixture")
            verify()

        token = _SHARED_LOCATION.set((identity, boot, check))
        try:
            check()
            yield check
        finally:
            _SHARED_LOCATION.reset(token)


@contextmanager
def jacksonville_location(device):
    """Use a shared fixture only when an explicit same-device owner is active."""
    shared = _SHARED_LOCATION.get()
    if shared is None:
        with _location_fixture(device) as check:
            yield check
        return
    identity, boot, check = shared
    if (device.serial, device.adb) != identity or device._boot_id() != boot:
        raise Incomplete("Shared location child names another Android device or boot")
    check()
    try:
        yield check
    finally:
        check()
