/****************************************************************************
 * RATGDO HomeKit
 * https://ratcloud.llc
 * https://github.com/PaulWieland/ratgdo
 *
 * Licensed under terms of the GPL-3.0 License.
 *
 * State shared by homekit.cpp and homekit_health.cpp only (ESP32). Before the
 * split (issue #169) these were file-scope statics of homekit.cpp; each is
 * still defined exactly once, in the file named below.
 */
#pragma once

#ifndef ESP8266
#include <Ticker.h>

// Defined in homekit.cpp
extern volatile bool rebooting;
extern volatile bool isPaired;
extern volatile uint32_t hapLastReadSec;
extern TaskHandle_t loopTaskHandleForHWM;
extern volatile size_t pairedControllersCount;
extern Ticker homekitHealthTicker;

constexpr uint32_t HOMEKIT_HEALTH_INTERVAL_MS = 180000; // 180s

// Defined in homekit_health.cpp
extern volatile uint32_t homekitHealthTicker_armCount;
extern volatile uint32_t homekitHealthTicker_lastArmFailedMs;
extern volatile bool hkCfgVerboseLogs;
void homekit_health_log();

// Uses the TAG of the file it is expanded in (both are "ratgdo-homekit").
// v34: dual-level log macro. When the user has enabled hkVerboseLogs,
// these lines emit at INFO (visible in default config). When OFF (default),
// they emit at DEBUG — invisible at the default INFO log level, but a
// developer can still see them by setting global log level to DEBUG
// without flipping the user toggle. Used for periodic 180s state-dump
// lines and post-action narration. Event-occurred lines (auto-recover
// fired, hint level transitions, pair state changes, WiFi disconnects)
// stay unconditional ESP_LOGW.
#define HK_DIAG_LOG(fmt, ...) \
    do { if (hkCfgVerboseLogs) ESP_LOGI(TAG, fmt, ##__VA_ARGS__); \
         else                  ESP_LOGD(TAG, fmt, ##__VA_ARGS__); } while (0)
#endif // not ESP8266
