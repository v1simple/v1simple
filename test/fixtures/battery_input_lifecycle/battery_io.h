#pragma once
// Actual BatteryManager declaration and methods. Only physical I/O is adapted.
#define Serial unusedDefaultSerial
#define digitalRead unusedDefaultDigitalRead
#define delay unusedDefaultDelay
#include "Arduino.h"
#undef Serial
#undef digitalRead
#undef delay
#include <cassert>
#include <cstdio>
#include <cstdarg>
#include <vector>
#define private public
#include "src/battery_manager.h"
#undef private
#include "audio_i2c_utils.h"
#include "battery_latch_shutdown_policy.h"
#include "poweroff_policy.h"

struct BatterySerial : SerialClass {
    std::string lastMessage;
    void flush() {}
    void printf(const char* format, ...) {
        char buffer[256];
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(buffer, sizeof(buffer), format, arguments);
        va_end(arguments);
        lastMessage = buffer;
    }
} Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
TwoWire tca9554Wire;
SemaphoreHandle_t tca9554WireMutex = nullptr;
static void* adc1_handle = nullptr;
static bool adcAvailable = true, adcReadOk = true, externallyPowered = true;
static bool bootLatchVerified = true, latchWriteOk = true, latchIsLow = false, pwrLow = false, bootLow = false;
static bool rearmWriteOk = true, rearmReadOk = true, rearmStuckLow = false;
static bool ext1SetupOk = true, sleepHold = false;
static unsigned latchRearms = 0, rearmReadbacks = 0;
static std::vector<uint8_t> backlightLevels;
static uint16_t voltageMv = 3800;
static uint32_t adcElapsedMs = 0, adcReads = 0;
static unsigned latchWrites = 0;
struct RailCut {};
struct Slept { uint64_t mask; };
int digitalRead(int pin) { return (pin == PWR_BUTTON_GPIO ? pwrLow : bootLow) ? LOW : HIGH; }
void delay(unsigned long ms) {
    mockMillis = static_cast<uint32_t>(mockMillis + ms);
    if (latchIsLow && !externallyPowered) throw RailCut{};
}
namespace waveshare_349 {
struct Hardware {
    bool detectAndConfigure() { return true; }
    void setBrightness(uint8_t level) { backlightLevels.push_back(level); }
    void forceBacklightOff() { setBrightness(0); }
    void holdBacklightForDeepSleep() { forceBacklightOff(); sleepHold = true; }
    void releaseBacklightSleepHold() { sleepHold = false; forceBacklightOff(); }
};
Hardware& hardware() { static Hardware h; return h; }
}
constexpr uint16_t kShutdownReadbackTimeoutMs = 50;
constexpr uint32_t kPowerButtonReleaseWaitMs = 1500, kBootButtonReleaseWaitMs = 250;
#ifdef LEGACY_GPIO_CLASSIFIER
constexpr battery_source_policy::Config kSourcePolicy{};
constexpr uint8_t kBootClassificationRounds = 2;
#endif
bool BatteryManager::initADC() { adc1_handle = adcAvailable ? reinterpret_cast<void*>(1) : nullptr; return adcAvailable; }
bool BatteryManager::initTCA9554() { return true; }
bool BatteryManager::latchPowerOn() { latchIsLow = !bootLatchVerified; return bootLatchVerified; }
bool BatteryManager::readADCMillivolts(uint16_t& value) {
    ++adcReads;
    delay(adcElapsedMs);
    if (!adc1_handle || !adcReadOk) return false;
    value = voltageMv; return true;
}
bool BatteryManager::setTCA9554PinWithBudget(uint8_t pin, bool high, TickType_t, int) {
    assert(pin == TCA9554_PWR_LATCH_PIN);
    if (high) {
        ++latchRearms;
        if (rearmWriteOk && !rearmStuckLow) latchIsLow = false;
        return rearmWriteOk;
    }
    ++latchWrites;
    if (latchWriteOk) latchIsLow = true;
    return latchWriteOk;
}
AudioI2cResult readTca9554RegisterWithTimeout(uint8_t, uint8_t& value, TickType_t, uint16_t) {
    if (latchRearms) {
        ++rearmReadbacks;
        if (!rearmReadOk) return AudioI2cResult::ReadFailed;
    }
    value = latchIsLow ? 0 : 1 << TCA9554_PWR_LATCH_PIN; return AudioI2cResult::Ok;
}
const char* audioI2cResultToString(AudioI2cResult) { return "fixture"; }
static bool watchdogFedAfterLatch = false, waitedForPowerButton = false;
int esp_task_wdt_reset() {
    watchdogFedAfterLatch = latchWrites > 0;
    return 0;
}
bool waitForPinHigh(uint8_t pin, uint32_t timeoutMs) {
    if (pin == PWR_BUTTON_GPIO) {
        assert(watchdogFedAfterLatch);
        waitedForPowerButton = true;
    }
    if (digitalRead(pin) == HIGH) return true;
    delay(timeoutMs); return digitalRead(pin) == HIGH;
}
uint64_t wakeMaskForPlan(const poweroff_policy::WakePlan& plan) {
    return 1ULL << (plan.input == poweroff_policy::WakeInput::PWR_GPIO16 ? PWR_BUTTON_GPIO : BOOT_BUTTON_GPIO);
}
using gpio_num_t = int;
using esp_err_t = int;
constexpr esp_err_t ESP_OK = 0;
enum { ESP_EXT1_WAKEUP_ANY_LOW, ESP_SLEEP_WAKEUP_EXT1 };
static uint64_t armedWakeMask = 0;
bool rtc_gpio_is_valid_gpio(gpio_num_t pin) { return pin >= 0 && pin <= 21; }
void rtc_gpio_pullup_en(gpio_num_t) {}
void rtc_gpio_pulldown_dis(gpio_num_t) {}
int gpio_get_level(gpio_num_t pin) { return digitalRead(pin); }
esp_err_t esp_sleep_enable_ext1_wakeup(uint64_t mask, int) {
    armedWakeMask = ext1SetupOk ? mask : 0;
    return ext1SetupOk ? ESP_OK : -1;
}
void esp_sleep_disable_wakeup_source(int) { armedWakeMask = 0; }
void esp_deep_sleep_start() { assert(armedWakeMask && sleepHold); throw Slept{armedWakeMask}; }
#include "src/battery_manager_button.cpp"
#include "battery_owners.inc"

static void resetBatteryIo() {
    watchdogFedAfterLatch = waitedForPowerButton = false;
    mockMillis = 0; bootLatchVerified = adcAvailable = adcReadOk = externallyPowered = latchWriteOk = true;
    rearmWriteOk = rearmReadOk = ext1SetupOk = true;
    rearmStuckLow = sleepHold = false;
    latchRearms = rearmReadbacks = 0;
    backlightLevels.clear();
    armedWakeMask = 0;
    latchIsLow = pwrLow = bootLow = false; voltageMv = 3800; latchWrites = 0; adcElapsedMs = adcReads = 0;
}
