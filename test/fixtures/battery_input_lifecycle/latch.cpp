#include <cassert>
#include <cstdio>
#include "Arduino.h"
#include "audio_i2c_utils.h"
#include "waveshare_349_hardware.h"
#define private public
#include "src/battery_manager.h"
#undef private
#include "src/audio_i2c_utils.cpp"

SerialClass Serial;
unsigned long mockMillis = 0, mockMicros = 0;
TwoWire tca9554Wire;
static unsigned forcedWrites = 0;
bool BatteryManager::setTCA9554Pin(uint8_t pin, bool high) {
    assert(pin == TCA9554_PWR_LATCH_PIN && high);
    ++forcedWrites;
    return true;
}
#include "latch_owners.inc"

int main() {
    BatteryManager battery;
    auto& wire = tca9554Wire;
    wire.queueEndTransmission(0); // probe
    wire.queueEndTransmission(2); // output register selection failed
    wire.queueRequestFrom(1, {0xff}); // unrelated byte must never be written back
    assert(!battery.initTCA9554());
    assert(wire.requestFromCalls == 0 && wire.transmissionHistory.size() == 2);

    wire.resetMock();
    wire.queueRequestFrom(1, {0x05});
    wire.queueRequestFrom(1, {0xc3});
    assert(battery.initTCA9554());
    const auto& transfers = wire.transmissionHistory;
    assert(transfers.size() == 5);
    assert(transfers[2].data == std::vector<uint8_t>({TCA9554_OUTPUT_PORT, 0x45}));
    assert(transfers[4].data == std::vector<uint8_t>({TCA9554_CONFIG_PORT, 0xa3}));

    wire.resetMock();
    wire.queueEndTransmission(2);
    wire.queueRequestFrom(1, {0xff});
    assert(!battery.latchPowerOn());
    assert(wire.requestFromCalls == 0 && forcedWrites == 0);

    for (uint8_t readback : {0x00, 0x40}) {
        wire.resetMock();
        forcedWrites = 0;
        wire.queueRequestFrom(1, {0});
        wire.queueRequestFrom(1, {readback});
        assert(battery.latchPowerOn() == (readback == 0x40));
        assert(forcedWrites == 1 && wire.requestFromCalls == 2);
    }
    puts("PASS boot latch preserves unrelated pins and requires confirmed high output");
}
