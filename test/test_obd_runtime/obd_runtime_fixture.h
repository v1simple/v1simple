#pragma once

#include <array>
#include <freertos/FreeRTOS.h>

// Keep the runtime declaration identical in every native fixture translation unit.
#define private public
#include "../../src/modules/obd/obd_runtime_module.h"
#undef private
