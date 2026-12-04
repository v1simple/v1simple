#!/usr/bin/env python3
"""Exercise settings recovery through the actual periodic runtime owners.

One fixture exercises the real settings store, NVS recovery and synchronizer.
Both link the production Drive recovery source. The connection fixture also
links Drive admission and exercises the coordinator and OBD runtime with
scripted BLE links and peripheral replies.
Maintenance also follows the real restore API through its post-restore callback,
periodic display application and a settings reload; panel writes are recorded.
Saved WiFi actions exercise HTTP and manager admission against the settings
store, then carry unavailable-password metadata through the browser editor.
"""
from pathlib import Path
import os
import shlex
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FIXTURE = ROOT / "test/fixtures/settings_runtime_recovery"


def between(source: str, start: str, end: str) -> str:
    if source.count(start) != 1 or source.count(end) != 1:
        raise AssertionError(f"Missing or ambiguous runtime boundary: {start!r}, {end!r}")
    first, last = source.index(start), source.index(end)
    if first >= last:
        raise AssertionError("Runtime boundaries reversed")
    return source[first:last]


def build_and_run(build: Path) -> None:
    source = (ROOT / "src/drive_runtime.cpp").read_text(encoding="utf-8")
    periodic = between(source, "void DriveRuntime::processPeriodicMaintenance(",
                       "void DriveRuntime::logDisplayConfiguration(")
    (build / "runtime_recovery.inc").write_text(periodic, encoding="utf-8")
    maintenance = (ROOT / "src/maintenance_runtime.cpp").read_text(encoding="utf-8")
    maintenance_owner = between(maintenance,
                                "void MaintenanceRuntime::initializeTouchAndDisplayControls()",
                                "bool MaintenanceRuntime::preservedPanicEvidencePresent(")
    maintenance_owner += between(maintenance, "bool MaintenanceRuntime::pollExitButton(",
                                 "bool MaintenanceRuntime::pollDownloadControls(")
    maintenance_owner += between(maintenance, "void MaintenanceRuntime::tick(uint32_t nowMs)",
                                 "void MaintenanceRuntime::stop()")
    (build / "maintenance_recovery.inc").write_text(maintenance_owner, encoding="utf-8")
    runtimes = (ROOT / "src/wifi_runtimes.cpp").read_text(encoding="utf-8")
    callback = between(runtimes, "        // syncAfterRestore\n", "        // ctx\n")
    callback = callback.split("[](void* ctx) {", 1)[1].rsplit("},", 1)[0]
    (build / "maintenance_restore_sync.inc").write_text(
        "void actualPostRestore(void* ctx) {" + callback + "}\n", encoding="utf-8")
    device_settings = between(runtimes, "WifiSettingsApiService::Runtime WiFiManager::makeSettingsRuntime()",
                              "WifiClientApiService::Runtime WiFiManager::makeWifiClientRuntime()")
    (build / "device_settings_runtime.inc").write_text(device_settings, encoding="utf-8")
    wifi = (ROOT / "src/wifi_client.cpp").read_text(encoding="utf-8")
    wifi_owner = between(
        wifi, "std::vector<WifiClientApiService::SavedNetworkSlotPayload> WiFiManager::getSavedNetworkSlots() const",
        "bool WiFiManager::disableWifiClient()")
    wifi_owner += between(wifi, "WifiClientApiService::SlotActionStatus WiFiManager::testSavedNetwork(",
                          "bool WiFiManager::enableWifiClientFromSavedCredentials()")
    (build / "wifi_credentials.inc").write_text(wifi_owner, encoding="utf-8")
    bootstrap = between(source, "void DriveRuntime::initializeStorageAndProfiles()",
                        "void DriveRuntime::initializeBle(")
    bootstrap += between(maintenance, "void MaintenanceRuntime::initializeStorageAndProfiles()",
                         "void MaintenanceRuntime::start(")
    (build / "persistent_bootstrap_adapters.inc").write_text(bootstrap, encoding="utf-8")
    compiler = shlex.split(os.environ.get("CXX", "clang++" if shutil.which("clang++") else "c++"))
    deps = ROOT / ".pio/libdeps/native-sanitized"
    includes = [build, ROOT, ROOT / "src", ROOT / "include", ROOT / "test/mocks",
                deps / "Unity/src", deps / "ArduinoJson/src"]
    flags = [
        "-std=c++17", "-DUNIT_TEST", f'-DPROJECT_DIR="{ROOT}"',
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-fno-omit-frame-pointer", "-g", *["-I" + str(path) for path in includes],
    ]
    fixtures = {
        "recovery": [ROOT / "src/drive_recovered_settings.cpp",
                     ROOT / "test/test_settings_persistence/display_nvs_persistence_tests.cpp"],
        "connection_admission": [ROOT / "src/drive_connection_admission.cpp",
                                 ROOT / "src/drive_recovered_settings.cpp",
                                 ROOT / "src/v1_settings_operation.cpp"],
        "maintenance": [ROOT / "test/test_settings_persistence/display_nvs_persistence_tests.cpp"],
        "wifi_credentials": [ROOT / "test/test_settings_persistence/display_nvs_persistence_tests.cpp"],
        "bootstrap": [],
    }
    for name, support in fixtures.items():
        executable = build / name
        # Each Drive fixture and its production sources share the same native adapters.
        adapter = ["-I" + str(FIXTURE / name)] if name in ("recovery", "connection_admission") else []
        subprocess.run(compiler + adapter + flags + [str(FIXTURE / f"{name}.cpp"),
            *[str(path) for path in support], "-x", "c++", str(deps / "Unity/src/unity.c"),
            "-o", str(executable)], check=True)
        editor_slot = build / "wifi_editor_slot.json"
        arguments = [str(editor_slot)] if name == "wifi_credentials" else []
        subprocess.run([str(executable), *arguments], check=True, env={**os.environ, "TMPDIR": str(build)})
        if name == "wifi_credentials":
            subprocess.run(["node", "--input-type=module", "-e", """
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
const { openWifiEditorState, buildWifiEditorRequest } = await import(process.argv[1]);
const slot = JSON.parse(readFileSync(process.argv[2], 'utf8'));
const editor = openWifiEditorState(slot.index, {
    mode: 'edit', ssid: slot.ssid, label: slot.label,
    hasExistingPassword: slot.hasPassword
});
editor.label = 'Renamed';
const request = buildWifiEditorRequest(editor, slot.ssid);
assert.equal(request.ssid, slot.ssid);
assert.equal(request.expectedSsid, slot.ssid);
assert.equal(request.label, 'Renamed');
assert.equal(request.expectedLabel, slot.label);
assert.equal(Object.hasOwn(request, 'password'), false);
assert.equal(Object.hasOwn(request, 'priority'), false);
console.log('Unavailable WiFi password listing preserves blank editor credentials: PASS');
""", (ROOT / "interface/src/lib/features/settings/wifiNetworkUiModel.js").as_uri(),
                str(editor_slot)], check=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="settings-runtime-recovery-") as temporary:
        build_and_run(Path(temporary))
