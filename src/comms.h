/****************************************************************************
 * RATGDO HomeKit
 * https://ratcloud.llc
 * https://github.com/PaulWieland/ratgdo
 *
 * Copyright (c) 2023-25 David A Kerr... https://github.com/dkerr64/
 * All Rights Reserved.
 * Licensed under terms of the GPL-3.0 License.
 *
 * Contributions acknowledged from
 * Brandon Matthews... https://github.com/thenewwazoo
 * Jonathan Stroud...  https://github.com/jgstroud
 * Haglerd...          https://github.com/Haglerd  (2025-26: forceClose handler, auto-close timer, auto-double-press)
 *
 */
#pragma once

// C/C++ language includes
#include <stdint.h>

extern void setup_comms();
extern void shutdown_comms();
extern void comms_loop();

extern GarageDoorCurrentState open_door();
extern GarageDoorCurrentState close_door(bool bypass_ttc = false);
// Force-close: simulates wall-button hold-to-close override on Sec+1.0 by
// queuing a DoorButtonPress, then deferring DoorButtonRelease by hold_ms
// (default 3500ms). This mimics the timing the GDO motor recognizes as a
// "manual override" — closing past a tripped photo-eye safety beam.
// Sec+2.0 falls back to normal close (no protocol-level hold concept exists).
// SAFETY: only call when the door is in a known-safe-to-close state.
extern void door_command_force_close(uint32_t hold_ms);
// v22 auto-close scheduler. Detaches whatever is currently scheduled and
// re-arms based on userConfig (off → nothing scheduled; ignoreWindow=on
// → 60s tick; window mode in-window → 60s tick; window mode out-of-
// window → one-shot until next window-start). Called from comms_setup
// at boot (single-threaded) and from auto_close_drain_pending_reschedule
// (main loop). Other call sites must use request_auto_close_reschedule
// instead — see below.
extern void update_auto_close_schedule();
// v23: deferred-reschedule pattern. Web request handlers and Ticker
// callbacks set the flag; the main loop drains it and invokes
// update_auto_close_schedule() in single-threaded context, so the
// Ticker's internal state can't be raced.
extern void request_auto_close_reschedule();
extern void auto_close_drain_pending_reschedule();
// v31: refresh the Ticker-safe cache of autoClose config values.
// Called at boot (after userConfig is loaded) and from the
// /setgdo settings-save path. Single-threaded — loopTask only.
extern void comms_refresh_auto_close_config();
// HK-FC: refresh forceCloseHoldMsCached after a /setgdo settings save.
// Loop-task only — same call discipline as comms_refresh_auto_close_config.
extern void comms_refresh_force_close_hold_ms();
// HK-FC: refresh forceCloseSingleHoldCached after a /setgdo settings save.
// false = legacy 2-attempt sequence; true = single continuous press hold.
// Loop-task only.
extern void comms_refresh_force_close_single_hold();
// Drains for the force-close deferred-arm and deferred-clear flags.
// Both run on loopTask via service_timer_loop and serialize all
// Ticker manipulation onto a single task. Audit findings #3, A, G.
extern void force_close_drain_pending_arm();
extern void force_close_drain_pending_clear();
// Cancel a pending force-close retry (see fcRetryPending in comms.cpp). Call
// at the entry of every user door request, before any early return.
extern void force_close_retry_cancel(const char *why);
// True while a force-close sequence owns the door button (hold, callback
// window or gap). Lets a user Open bypass "already open" guards to cancel it.
extern bool force_close_in_progress();
#if defined(ESP8266) || !defined(USE_GDOLIB)
extern GarageDoorCurrentState toggle_door(bool bypass_ttc = false);
#endif
extern void delayFnCall(uint32_t ms, void (*callback)(), bool preempt_force_close = true);
#ifndef USE_GDOLIB
extern void send_get_status();
extern void send_get_openings();
extern void send_get_battery();
extern void send_cancel_ttc();
extern void send_set_ttc(uint16_t seconds);
#endif
extern bool set_lock(bool value, bool verify = true);
extern bool set_light(bool value, bool verify = true);
extern void toggle_light();
extern bool sec1_light_press(uint32_t delay = 0); // false = press not queued
extern void sec1_light_release(uint8_t howManyReleases = 2, uint32_t delay = 0);

extern void save_rolling_code();
extern void reset_door();

extern uint32_t is_ttc_active();

extern uint32_t id_code;
extern uint32_t rolling_code;
extern uint32_t doorControlType;
// True while the door is Stopped and it stopped on its way up (defined in comms.cpp).
extern volatile bool doorStoppedWhileOpening;
extern GarageDoorCurrentState doorState;
extern bool comms_setup_done;
extern bool comms_status_done;

struct __attribute__((aligned(4))) ForceRecover
{
    uint32_t push_count;
    _millis_t timeout;
    bool enable;
};
extern ForceRecover force_recover;

// For door open/close duration
constexpr uint32_t DOOR_MAX_HISTORY = 6;            // Number of door operations to average across
constexpr uint32_t DOOR_MAX_DURATION = (45 * 1000); // Maximum time it should take to open/close a door
constexpr uint32_t DOOR_MIN_DURATION = (3 * 1000);  // Minimum time it should take to open/close a door

struct DoorHistory
{
    uint32_t max = DOOR_MAX_HISTORY;
    uint32_t count = 0;
    uint32_t duration[DOOR_MAX_HISTORY] = {0};
};

extern struct DoorHistory openHistory;
extern struct DoorHistory closeHistory;

// Entry n of a door history ring, counting back from the newest (n = 1).
#define doorHistoryAt(h, n) ((h).duration[((h).count + DOOR_MAX_HISTORY - (n)) % DOOR_MAX_HISTORY])
#define openHistoryAt(n) doorHistoryAt(openHistory, n)
#define closeHistoryAt(n) doorHistoryAt(closeHistory, n)
// Old names: they share a name with the structs above (issue #226). Kept only
// until web.cpp uses openHistoryAt/closeHistoryAt; then delete these two.
#define openHistory(n) openHistoryAt(n)
#define closeHistory(n) closeHistoryAt(n)
