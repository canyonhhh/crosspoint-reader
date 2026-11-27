#pragma once

#include <BoardConfig.h>

#include <cstdint>

class HalDisplay;
class HalGPIO;
class HalPowerManager;

namespace trmnl {

constexpr char CONFIG_PATH[] = "/.crosspoint/trmnl.json";

#if FREEINK_DEVICE_X4

// True when this boot is an RTC timer deep-sleep wakeup with valid TRMNL RTC state.
// Checked at the very top of setup() before gpio.begin() or Storage.begin().
bool hasPendingTimerWake();

// Called during enterDeepSleep() before Storage.prepareForDeepSleep().
// Loads /.crosspoint/trmnl.json (and WIFI_STORE fallback), refreshes RTC state,
// and returns the first sleep interval in seconds — or 0 when disabled (normal power-off).
uint32_t prepareForSleep(HalGPIO& gpio);

// Fast-path handler for WakeupReason::Timer.
// Normally enters deep sleep and never returns; returns only if the user holds the
// power button during the wake so setup() can continue into a normal CrossPoint boot.
void runTimerWake(HalGPIO& gpio, HalPowerManager& powerManager, HalDisplay& display);

#else

inline bool hasPendingTimerWake() { return false; }
inline uint32_t prepareForSleep(HalGPIO&) { return 0; }
inline void runTimerWake(HalGPIO&, HalPowerManager&, HalDisplay&) {}

#endif

}  // namespace trmnl
