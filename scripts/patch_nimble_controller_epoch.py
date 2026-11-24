"""Report the pinned controller lifecycle to the application's radio owner."""
from pathlib import Path
import hashlib

ORIGINAL = "b2aa1d2334da344df8d2a44b043f8e862d6f945e1aa02bd237b1a39655861e2a"
PATCHED = "12a204787e12f9b6fdae107137ad50a8ffe9b996b562af3833957461cc3101be"
EDITS = [
    (
        'void NimBLEDevice::onReset(int reason) {',
        'extern "C" void recordHostReset();\nextern "C" void recordHostSync();\n\nvoid NimBLEDevice::onReset(int reason) {',
    ),
    (
        '    m_synced = false;',
        '    m_synced = false;\n    recordHostReset();',
    ),
    (
        '    m_synced = true;',
        '    m_synced = true;\n    recordHostSync();',
    ),
    (
        '        if (rc == 0) {\n# if MYNEWT_VAL(BLE_ROLE_OBSERVER)',
        '        if (rc == 0) {\n            recordHostReset();\n# if MYNEWT_VAL(BLE_ROLE_OBSERVER)',
    ),
]


def apply_file(path, original, patched, edits):
    data = path.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if digest == patched:
        return
    if digest != original:
        raise ValueError("Unexpected pinned NimBLE source")
    for old, new in edits:
        if data.count(old.encode()) != 1:
            raise ValueError("Unexpected controller lifecycle site")
        data = data.replace(old.encode(), new.encode())
    if hashlib.sha256(data).hexdigest() != patched:
        raise ValueError("Controller patch did not match pinned result")
    path.write_bytes(data)


def apply(directory):
    apply_file(directory / "NimBLEDevice.cpp", ORIGINAL, PATCHED, EDITS)
    apply_file(directory / "nimble/nimble/host/src/ble_hs.c",
               "8232c5a8721f8a75dc08dd93a7b7a1690c16a57f0c8f4660029c45e5a27be324",
               "c867c9fd07a72d37e6cb6f73d8aaa1ff14ff8dc74e40b61398f766ba4e2bbfd9",
               [(
                   "    ble_hs_reset_reason = reason;\n"
                   "    ble_npl_eventq_put(ble_hs_evq, &ble_hs_ev_reset);",
                   "    extern void recordHostReset(void);\n"
                   "    recordHostReset();\n"
                   "    ble_hs_reset_reason = reason;\n"
                   "    ble_npl_eventq_put(ble_hs_evq, &ble_hs_ev_reset);",
               )])


if "Import" in globals():
    Import("env")  # noqa: F821
    path = Path(env.subst("$PROJECT_LIBDEPS_DIR")) / env["PIOENV"] / "NimBLE-Arduino/src"  # noqa: F821
    try:
        apply(path)
    except (OSError, ValueError) as error:
        print(f"[patch_nimble_controller_epoch] {error}")
        env.Exit(1)  # noqa: F821
