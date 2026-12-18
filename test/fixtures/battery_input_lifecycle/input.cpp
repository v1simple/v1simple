#include "battery_io.h"

static void tick(BatteryManager& battery, uint32_t time) { mockMillis = time; battery.update(); }
static void bootHeldDoesNotBecomeUsb() {
    resetBatteryIo(); pwrLow = true; voltageMv = 3100;
    BatteryManager battery; assert(battery.begin());
    for (uint32_t time = 100; time <= 6000; time += 100) {
        tick(battery, time);
        assert(!battery.processPowerButton());
        assert(battery.isOnBattery()); // Unknown must retain protection, even past the old 3s USB threshold.
        assert(battery.criticalProtectionRequired());
    }
    pwrLow = false; assert(!battery.processPowerButton());
    pwrLow = true; mockMillis = 7000; assert(!battery.processPowerButton());
    mockMillis = 8999; assert(!battery.processPowerButton());
    mockMillis = 9000; assert(battery.processPowerButton());
}
static void inputDoesNotChangeVoltagePresenceOrProtection() {
    for (bool external : {false, true}) {
        for (uint16_t voltage : {0, 3100, 3800}) {
            resetBatteryIo(); externallyPowered = external; voltageMv = voltage;
            BatteryManager battery; assert(battery.begin());
            assert(!battery.processPowerButton()); // Establish released-at-boot guard.
            const bool present = battery.hasBattery(), critical = battery.criticalProtectionRequired();
            for (uint32_t time = 100; time <= 6000; time += 100) {
                pwrLow = time >= 1000 && time < 5000;
                tick(battery, time); (void)battery.processPowerButton();
                assert(battery.hasBattery() == present);
                assert(battery.criticalProtectionRequired() == critical);
                assert(battery.getVoltageMillivolts() == voltage);
            }
        }
    }
}
static void failedAdcStillPermitsReleasedThenHeldButton() {
    resetBatteryIo(); adcAvailable = false;
    BatteryManager battery; assert(battery.begin()); assert(!battery.hasBattery());
    assert(!battery.criticalProtectionRequired()); assert(!battery.processPowerButton());
    pwrLow = true; mockMillis = UINT32_MAX - 999; assert(!battery.processPowerButton());
    mockMillis = 999; assert(!battery.processPowerButton());
    mockMillis = 1000; assert(battery.processPowerButton());
}
static void requireBacklightStayedOff() {
    assert(backlightLevels.size() > 1 && backlightLevels.back() == 0);
    for (size_t i = 1; i < backlightLevels.size(); ++i) {
        assert(backlightLevels[i] <= backlightLevels[i - 1]);
    }
}
static void shutdownTriesLatchThenReleasedWakeFallback() {
    for (bool external : {false, true}) {
        for (bool pressed : {false, true}) {
            resetBatteryIo(); externallyPowered = external;
            BatteryManager battery; assert(battery.begin()); pwrLow = pressed;
            backlightLevels.push_back(pressed ? 0 : 20);
            bool terminated = false;
            try { (void)battery.powerOff(); }
            catch (const RailCut&) { assert(!external); terminated = true; }
            catch (const Slept& sleep) {
                assert(external);
                assert(sleep.mask == (1ULL << (pressed ? BOOT_BUTTON_GPIO : PWR_BUTTON_GPIO)));
                terminated = true;
            }
            assert(terminated && latchWrites == 1 && latchRearms == 0);
            assert(waitedForPowerButton == external);
            requireBacklightStayedOff();
        }
    }
    resetBatteryIo(); latchWriteOk = false;
    BatteryManager battery; assert(battery.begin()); pwrLow = bootLow = true;
    assert(!battery.powerOff()); // Both asserted: no immediate-wake sleep loop.
    assert(latchWrites == 1);
}
static void abortedSleepRestoresLatchAndStaysDark() {
    for (bool held : {false, true}) {
        for (uint8_t brightness : {0, 20, 255}) {
            resetBatteryIo();
            BatteryManager battery;
            assert(battery.begin());
            backlightLevels.push_back(brightness);
            pwrLow = bootLow = held;
            ext1SetupOk = held;  // Inactive inputs take the EXT1 configuration failure path.
            assert(!battery.powerOff());
            assert(!sleepHold && latchWrites == 1 && latchRearms == 1 && rearmReadbacks == 1);
            assert(Serial.lastMessage.find("battery_latch=high_verified") != std::string::npos);
            requireBacklightStayedOff();
            externallyPowered = false;
            delay(1); // The modeled battery rail must survive USB removal after resume.
        }
    }
}
static void failedRearmIsReportedAsUnverified() {
    for (int failedStep = 0; failedStep < 3; ++failedStep) {
        resetBatteryIo();
        mockMillis = UINT32_MAX - 2500;
        BatteryManager battery;
        assert(battery.begin());
        pwrLow = bootLow = true;
        rearmWriteOk = failedStep != 0;
        rearmReadOk = failedStep != 1;
        rearmStuckLow = failedStep == 2;
        assert(!battery.powerOff());
        assert(!sleepHold && latchRearms == 1);
        assert(rearmReadbacks == (rearmWriteOk ? 1u : 0u));
        assert(Serial.lastMessage.find("battery_latch=unverified") != std::string::npos);
        pwrLow = bootLow = false;
        const uint32_t resumed = static_cast<uint32_t>(mockMillis);
        for (uint32_t ms = 1; ms < 3000; ++ms) tick(battery, resumed + ms);
        assert(latchRearms == 3); // One initial attempt plus one per second, across clock rollover.
        rearmWriteOk = rearmReadOk = true;
        rearmStuckLow = false;
        tick(battery, resumed + 3000);
        assert(!latchIsLow && latchRearms == 4 && rearmReadbacks > 0);
        for (uint32_t ms = 3001; ms <= 6000; ++ms) tick(battery, resumed + ms);
        assert(latchRearms == 4); // Verified output ends recovery ownership.
        externallyPowered = false;
        delay(1);
    }
}
static void periodicVoltageAttemptsHaveTheirOwnCadence() {
    resetBatteryIo();
    mockMillis = UINT32_MAX - 8000;
    const uint32_t boot = static_cast<uint32_t>(mockMillis);
    voltageMv = 0;
    BatteryManager battery;
    assert(battery.begin() && adcReads == 1);
    for (uint32_t delta = 1; delta < 10000; ++delta) tick(battery, boot + delta);
    assert(adcReads == 1 && !battery.hasBattery());
    voltageMv = 3800;
    tick(battery, boot + 10000);
    assert(adcReads == 2 && battery.hasBattery());
    const auto validSample = battery.voltageSampleSequence();
    adcReadOk = false;
    for (uint32_t delta = 20000; delta < 30000; ++delta) tick(battery, boot + delta);
    assert(adcReads == 3 && battery.voltageSampleSequence() == validSample);
    adcReadOk = true;
    assert(battery.refreshVoltage() && adcReads == 4 && battery.voltageSampleSequence() != validSample);
    tick(battery, boot + 30000);
    assert(adcReads == 4); // The independent confirmation also refreshed the regular reading.
}
static void oneShutdownRequestPerPhysicalHold() {
    resetBatteryIo();
    BatteryManager battery;
    assert(battery.begin());
    pwrLow = false;
    assert(!battery.processPowerButton());
    pwrLow = true;
    mockMillis = 300;
    assert(!battery.processPowerButton());
    mockMillis = 2300;
    assert(battery.processPowerButton());
    latchWriteOk = false;
    bootLow = true;
    assert(!battery.powerOff());
    mockMillis = 5000;
    assert(!battery.processPowerButton());
    pwrLow = false;
    assert(!battery.processPowerButton());
    pwrLow = true;
    assert(!battery.processPowerButton());
    mockMillis = 7000;
    assert(battery.processPowerButton());
}
static void failedBootVerificationRetriesUntilHigh() {
    resetBatteryIo();
    mockMillis = UINT32_MAX - 500;
    bootLatchVerified = false;
    BatteryManager battery;
    assert(battery.begin());
    const auto boot = static_cast<uint32_t>(mockMillis);
    tick(battery, boot + 999);
    assert(latchRearms == 0);
    tick(battery, boot + 1000);
    assert(!latchIsLow && latchRearms == 1 && rearmReadbacks == 1);
    tick(battery, boot + 2000);
    assert(latchRearms == 1);
}

int main() {
    failedBootVerificationRetriesUntilHigh();
    periodicVoltageAttemptsHaveTheirOwnCadence(); puts("PASS zero and failed ADC attempts are paced; explicit confirmation remains immediate");
    abortedSleepRestoresLatchAndStaysDark(); puts("PASS aborted sleep re-arms battery power and leaves dim or dark panels dark");
    failedRearmIsReportedAsUnverified(); puts("PASS failed latch write, readback or stuck output cannot report recovered battery power");
    oneShutdownRequestPerPhysicalHold();
    bootHeldDoesNotBecomeUsb(); puts("PASS boot-held PWR retains protection, release then separate 2s hold works");
    inputDoesNotChangeVoltagePresenceOrProtection(); puts("PASS both supplies, no-cell/critical/normal ADC and hold/release preserve voltage policy");
    failedAdcStillPermitsReleasedThenHeldButton(); puts("PASS failed ADC preserves button, including clock rollover");
    shutdownTriesLatchThenReleasedWakeFallback(); puts("PASS actual shutdown owner cuts modeled battery or sleeps with inactive wake input; both-held aborts");
}
