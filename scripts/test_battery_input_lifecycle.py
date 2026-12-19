#!/usr/bin/env python3
"""Exercise actual battery boot/input/voltage/shutdown owners with hardware adapters.

GPIO, ADC, I2C and rail/sleep effects are scripted. This checks software ordering
and policy; it does not qualify physical supply sensing, drain or wake behavior.
"""
from pathlib import Path
import subprocess
import tempfile

from native_fixture import cxx, function

ROOT = Path(__file__).resolve().parents[1]
FIXTURE = ROOT / "test/fixtures/battery_input_lifecycle"


def write_owners(build: Path, source_root: Path = ROOT) -> bool:
    source = (source_root / "src/battery_manager.cpp").read_text()
    signatures = [
        "BatteryManager::BatteryManager()", "bool BatteryManager::begin()",
        "bool BatteryManager::isOnBattery()", "bool BatteryManager::hasBattery()",
        "void BatteryManager::update()", "bool BatteryManager::refreshVoltage()",
        "bool BatteryManager::restoreLatchAfterAbort(", "uint16_t BatteryManager::getVoltageMillivolts()",
        "uint8_t BatteryManager::getPercentage()", "bool BatteryManager::isCritical()",
        "bool BatteryManager::criticalProtectionRequired()", "bool BatteryManager::isPowerButtonPressed()",
        "bool BatteryManager::processPowerButton()", "bool wakeMaskIsInactive(",
        "void releaseBacklightSleepHoldAfterAbort()", "bool BatteryManager::enterDeepSleep(",
        "bool BatteryManager::powerOff()",
    ]
    # Allows the identical input regression to run against the earlier source
    # without changing the checkout or replacing the owning method under test.
    previous_blanking = "static void blankPanelBacklightForSleepOrPowerOff()"
    if previous_blanking in source:
        signatures.insert(0, previous_blanking)
    old_classifier = "battery_source_policy::Result BatteryManager::observeSourceRound("
    if old_classifier in source:
        signatures.append(old_classifier)
    (build / "battery_owners.inc").write_text("\n\n".join(function(source, s) for s in signatures))
    return old_classifier in source


def build_and_run(build: Path, source_root: Path = ROOT) -> None:
    legacy_classifier = write_owners(build, source_root)
    compiler = cxx()
    includes = [build, source_root, source_root / "include", ROOT / "include", ROOT / "test/mocks"]
    flags = ["-std=c++17", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             "-fno-omit-frame-pointer", "-g", *["-I" + str(p) for p in includes]]
    if legacy_classifier:
        flags.append("-DLEGACY_GPIO_CLASSIFIER")
    executable = build / "battery-input"
    subprocess.run(compiler + flags + [str(FIXTURE / "input.cpp"), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)

    source = (source_root / "src/battery_manager.cpp").read_text()
    latch = ["BatteryManager::BatteryManager()", "bool BatteryManager::initTCA9554()",
             "bool BatteryManager::latchPowerOn()"]
    (build / "latch_owners.inc").write_text("\n\n".join(function(source, s) for s in latch))
    executable = build / "battery-latch"
    subprocess.run(compiler + flags + [str(FIXTURE / "latch.cpp"), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="battery-input-lifecycle-") as directory:
        build_and_run(Path(directory))
