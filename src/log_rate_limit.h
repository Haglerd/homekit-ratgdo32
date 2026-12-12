/****************************************************************************
 * RATGDO HomeKit
 * https://ratcloud.llc
 * https://github.com/PaulWieland/ratgdo
 *
 * Licensed under terms of the GPL-3.0 License.
 *
 * Contributions acknowledged from
 * Haglerd...          https://github.com/Haglerd
 *
 */
#pragma once

// C/C++ language includes
#include <stdint.h>

// Rate-limited burst log: log the first event at once, then at most one line
// per LOG_WINDOW_MS carrying the count of events suppressed in between.
// Each call site keeps its own two counters, reads its own clock and writes
// its own log line; these helpers only do the window test and the reset:
//
//     uint32_t deltaMs;
//     if (log_window_due(lastMs, suppressed, nowMs, deltaMs))
//     {
//         ... log, with "[+%u suppressed in last %ums]" if suppressed > 0 ...
//         log_window_logged(lastMs, suppressed, nowMs);
//     }
//
// lastMs == 0 means nothing logged yet, so the first event is always due.
// Unsigned delta, wrap-safe. Not thread-safe: same as the plain statics the
// call sites already use.
constexpr uint32_t LOG_WINDOW_MS = 5000UL;

// True when a line is due (deltaMs is set either way). When not due, counts
// the event as suppressed.
static inline bool log_window_due(uint32_t lastMs, uint32_t &suppressed, uint32_t nowMs, uint32_t &deltaMs)
{
    deltaMs = (lastMs == 0) ? UINT32_MAX : (uint32_t)(nowMs - lastMs);
    if (deltaMs > LOG_WINDOW_MS)
        return true;
    suppressed++;
    return false;
}

// Call after writing the line: starts a new window.
static inline void log_window_logged(uint32_t &lastMs, uint32_t &suppressed, uint32_t nowMs)
{
    lastMs = nowMs;
    suppressed = 0;
}
