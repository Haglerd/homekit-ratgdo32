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
 * Haglerd...          https://github.com/Haglerd  (2025-26: forceClose handler, auto-close timer, auto-double-press)
 *
 * Auto-close timer: config cache, window/scheduler and the Ticker check that
 * fires door_command_force_close(). Moved verbatim out of comms.cpp (issue
 * #168); shared state is declared in comms_internal.h.
 */

// Arduino includes
#include <Ticker.h>

// RATGDO project includes
#include "ratgdo.h"
#include "config.h"
#include "comms.h"
#include "comms_internal.h"

static const char *TAG = "ratgdo-comms";

// time(NULL) below this (Sep 2001) means SNTP has not set the clock yet.
#define NTP_EPOCH_MIN 1000000000

// Auto-close (fork addition) — fires force-close when door has been Open
// longer than autoCloseMinutes AND current local hour is in the user's
// auto-close window. v38 (audit W6): comment corrected. The variable
// holds a snapshot of millis() at the door's CURR_OPEN transition (NOT
// time(NULL) wallclock seconds despite an earlier comment claim). uint32_t
// holds 49.7 days of millis(); the elapsed-time check at checkAutoClose
// (`nowMillis - doorOpenedAtMillis`) uses unsigned subtraction which is
// wrap-safe modulo 2^32 — so the *behavior* survives the ~50-day rollover
// even though the *implementation* isn't wallclock-based as the prior
// comment implied. volatile: written in update_door_state (loopTask via
// the door state-change callback), read from checkAutoClose (esp_timer
// Ticker). 32-bit reads/writes are atomic on Xtensa so no mutex needed,
// but the compiler must not cache.
volatile uint32_t doorOpenedAtMillis = 0;
volatile bool autoCloseFiredThisCycle = false;
// autoCloseTicker is defined in comms.cpp (unchanged construction order).
static void checkAutoClose();  // forward — defined later in file
// Deferred reschedule flag — request_auto_close_reschedule sets it from
// any context; service_timer_loop drains it on loopTask so Ticker
// detach/attach is single-threaded.
static volatile bool autoCloseRescheduleRequested = false;

// Ticker-safe cache of auto-close config. checkAutoClose runs in
// esp_timer context and userSettings::get is mutex-free, so direct
// reads would race the loopTask /setgdo writer (variant tear).
// Cached statics are refreshed on loopTask only — stable for any
// Ticker tick reading them. Same pattern as the watchdog config cache.
// Defaults match userSettings constructor defaults so reads before the
// first refresh are safe.
static volatile uint32_t cachedAutoCloseMinutes      = 0;
// Hold time the auto-close force-close uses: the configured hold for the
// active press mechanic. Cached because checkAutoClose runs on the esp_timer
// task and must not read userConfig. Default matches the old fixed value.
static volatile uint32_t cachedAutoCloseHoldMs       = FORCE_CLOSE_HOLD_MS_DEFAULT;
static volatile bool     cachedAutoCloseIgnoreWindow = false;
// v43 (audit W27): defaults pulled from config.h so the four sites that
// hard-code 1320/360 (config.cpp defaults table, this cache, and the
// frontend mirrors documented in config.h) stay in lockstep when bumped.
static volatile uint32_t cachedAutoCloseStartMinutes = AUTO_CLOSE_DEFAULT_START_MIN;  // 22:00
static volatile uint32_t cachedAutoCloseEndMinutes   = AUTO_CLOSE_DEFAULT_END_MIN;    // 06:00
static volatile bool     cachedAutoCloseEnabled      = false;

void comms_refresh_auto_close_config()
{
    // v38 (audit W3): release/acquire ordering pair. Writers run on
    // loopTask (settings-save / boot bootstrap); readers run on
    // esp_timer task (autoCloseTicker → checkAutoClose / autoCloseInWindow).
    // Pre-v38 plain volatile stores left a window where a Ticker tick
    // could observe `cachedAutoCloseEnabled=true` (new value visible)
    // but `cachedAutoCloseMinutes=0` (old value still cached) — one
    // tick wide, self-correcting on the next tick, but discipline gap.
    // RELAXED on the first four because the RELEASE on the LAST store
    // (cachedAutoCloseEnabled) orders all earlier writes; readers do
    // the matching ACQUIRE on cachedAutoCloseEnabled first.
#ifndef ESP8266
    __atomic_store_n(&cachedAutoCloseHoldMs,
                     userConfig->getForceCloseSingleHold() ? userConfig->getForceCloseHoldMsSingle()
                                                           : userConfig->getForceCloseHoldMs(),
                     __ATOMIC_RELAXED);
#endif
    __atomic_store_n(&cachedAutoCloseMinutes,      userConfig->getAutoCloseMinutes(),      __ATOMIC_RELAXED);
    __atomic_store_n(&cachedAutoCloseIgnoreWindow, userConfig->getAutoCloseIgnoreWindow(), __ATOMIC_RELAXED);
    __atomic_store_n(&cachedAutoCloseStartMinutes, userConfig->getAutoCloseStartMinutes(), __ATOMIC_RELAXED);
    __atomic_store_n(&cachedAutoCloseEndMinutes,   userConfig->getAutoCloseEndMinutes(),   __ATOMIC_RELAXED);
    __atomic_store_n(&cachedAutoCloseEnabled,      userConfig->getAutoClose(),             __ATOMIC_RELEASE);
    ESP_LOGD(TAG, "AUTO-CLOSE config refreshed: enabled=%d minutes=%u start=%u end=%u ignoreWindow=%d",
             (int)__atomic_load_n(&cachedAutoCloseEnabled,      __ATOMIC_RELAXED),
             (unsigned)__atomic_load_n(&cachedAutoCloseMinutes, __ATOMIC_RELAXED),
             (unsigned)__atomic_load_n(&cachedAutoCloseStartMinutes, __ATOMIC_RELAXED),
             (unsigned)__atomic_load_n(&cachedAutoCloseEndMinutes,   __ATOMIC_RELAXED),
             (int)__atomic_load_n(&cachedAutoCloseIgnoreWindow, __ATOMIC_RELAXED));
}

#ifndef USE_GDOLIB
// Compute whether wallclock NOW is inside the configured auto-close
// window. Sets *outNowMOD to the current minute-of-day (or 0 if NTP
// not synced). Returns false if NTP is not synced (caller should warn
// + skip the window check rather than firing).
static bool autoCloseInWindow(uint32_t *outNowMOD)
{
    time_t now = time(NULL);
    if (now < NTP_EPOCH_MIN) {
        if (outNowMOD) *outNowMOD = 0;
        return false;
    }
    struct tm lt;
    localtime_r(&now, &lt);
    uint32_t nowMOD = (uint32_t)lt.tm_hour * 60 + (uint32_t)lt.tm_min;
    // v31.2: read from the Ticker-safe cache. autoCloseInWindow is
    // called from checkAutoClose (Ticker context) AND from
    // update_auto_close_schedule (loopTask). The cache is refreshed
    // synchronously on loopTask, so loopTask callers see fresh
    // values either way; Ticker callers no longer race on userConfig.
    // v38 (audit W3): RELAXED — caller has already done ACQUIRE on
    // cachedAutoCloseEnabled (update_auto_close_schedule) or
    // cachedAutoCloseIgnoreWindow (checkAutoClose), so all the
    // RELAXED-stored values from comms_refresh_auto_close_config are
    // already visible to this thread.
    uint32_t startMOD = __atomic_load_n(&cachedAutoCloseStartMinutes, __ATOMIC_RELAXED);
    uint32_t endMOD   = __atomic_load_n(&cachedAutoCloseEndMinutes,   __ATOMIC_RELAXED);
    if (outNowMOD) *outNowMOD = nowMOD;
    // v23: treat start == end as "always in window" — matches user
    // intent for "00:00 to 00:00 means all day," and avoids the silent
    // never-fire trap if a user accidentally fingers the same time
    // into both fields. Previously returned false here, which combined
    // with update_auto_close_schedule's logic to schedule a one-shot
    // for "next start" → fire → in_window=false → schedule again →
    // forever no-op without any log warning. Always-in-window is
    // strictly safer (the autoCloseMinutes threshold + door=Open guard
    // still apply, so it doesn't fire automatically just because the
    // setting is degenerate).
    if (startMOD == endMOD) return true;
    if (startMOD < endMOD) return (nowMOD >= startMOD && nowMOD < endMOD);
    return (nowMOD >= startMOD || nowMOD < endMOD);
}

// Compute seconds from NOW until the next window-start edge. Used by
// the one-shot scheduler to sleep through the inactive period instead
// of waking every 60s. Assumes NTP is synced (caller checks).
//
// W44 (DST spring-forward / fall-back edge case):
// `autoCloseInWindow` and the start-of-day computation here both run
// against `localtime_r`, so they SEE DST. SNTP's `time_is_set`
// callback fires only when the wallclock is initially set or stepped
// — not on DST transitions, which are a localtime-view event, not a
// clock event. So if we sleep ~22 hours waiting for next window-start,
// a DST shift in the middle of that sleep silently moves the actual
// fire-time by ±1 h relative to local-time intent.
//
// Mitigation (option-A): cap the long-sleep horizon at 30 minutes so
// we re-evaluate the window cadence at most 30 min after any DST
// transition. The scheduler chains: each time the 30-min cap fires,
// update_auto_close_schedule re-runs, calls localtime_r afresh
// (which DOES respect DST), and either schedules another 30-min cap
// or transitions to the 60s in-window tick. Worst-case DST drift is
// then bounded to 30 min instead of "until next 23h cap fires."
static uint32_t autoCloseSecsUntilNextStart()
{
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    uint32_t nowSecOfDay = (uint32_t)lt.tm_hour * 3600 + (uint32_t)lt.tm_min * 60 + (uint32_t)lt.tm_sec;
    // v31.2: read from cache for consistency with autoCloseInWindow.
    // This call site is loopTask-only (caller is
    // update_auto_close_schedule, single-threaded post-v31 #5), so
    // the cache vs userConfig distinction doesn't matter here for
    // race-safety — using the cache keeps all auto-close key reads
    // unified.
    // v38 (audit W3): RELAXED — caller has already done ACQUIRE.
    uint32_t startMOD = __atomic_load_n(&cachedAutoCloseStartMinutes, __ATOMIC_RELAXED);
    uint32_t startSecOfDay = startMOD * 60;
    uint32_t delta;
    if (startSecOfDay > nowSecOfDay) {
        delta = startSecOfDay - nowSecOfDay;
    } else {
        // Window-start has already passed today; next start is tomorrow.
        delta = (24U * 3600U) - nowSecOfDay + startSecOfDay;
    }
    if (delta < 30U) delta = 30U;          // never sleep less than 30s
    // W44: cap at 30 min so DST transitions can't silently shift the
    // fire-time by ±1 h. update_auto_close_schedule re-evaluates on
    // each wake-up — the "real" next-window-start computation below
    // still picks the correct edge after DST.
    constexpr uint32_t W44_DST_MAX_SLEEP_SECS = 30U * 60U;
    if (delta > W44_DST_MAX_SLEEP_SECS) delta = W44_DST_MAX_SLEEP_SECS;
    return delta;
}

// v22 scheduler entry. Called at boot and whenever the user saves
// auto-close settings (web.cpp setting-save path). Detaches whatever
// is currently scheduled and re-arms based on the current config:
//   * autoClose=off            → nothing scheduled, nothing fires
//   * autoClose=on, ignoreWindow=on → 60s recurring tick
//   * autoClose=on, ignoreWindow=off, in window → 60s recurring tick
//   * autoClose=on, ignoreWindow=off, outside window → one-shot timer
//     to next window-start edge, which then re-calls this scheduler
void update_auto_close_schedule()
{
    // detach autoCloseTicker: re-scheduling auto-close based on fresh config
    // (boot, settings save, or periodic re-arm). Distinct from TTCtimer; no
    // force-close interaction.
    autoCloseTicker.detach();
    // v31 final: read from cache for full consistency. All five
    // auto-close config reads in comms.cpp now go through the cache.
    // v38 (audit W3): ACQUIRE on the first read (Enabled) pairs with
    // the RELEASE store in comms_refresh_auto_close_config. Subsequent
    // reads of the cache family in this function are RELAXED.
    if (!__atomic_load_n(&cachedAutoCloseEnabled, __ATOMIC_ACQUIRE)) {
        ESP_LOGD(TAG, "AUTO-CLOSE: disabled, no schedule");
        return;
    }
    if (__atomic_load_n(&cachedAutoCloseIgnoreWindow, __ATOMIC_RELAXED)) {
        autoCloseTicker.attach_ms(60U * 1000U, checkAutoClose);
        ESP_LOGD(TAG, "AUTO-CLOSE: ignoreWindow=on — 60s recurring tick scheduled");
        return;
    }
    // Window mode. NTP required; without it we can't know "outside the window."
    time_t now = time(NULL);
    if (now < NTP_EPOCH_MIN) {
        ESP_LOGW(TAG, "AUTO-CLOSE: window mode enabled but NTP not synced. "
                      "Falling back to 60s tick — firing will be skipped until NTP syncs. "
                      "Either enable NTP in settings, or tick 'Ignore time window'.");
        autoCloseTicker.attach_ms(60U * 1000U, checkAutoClose);
        return;
    }
    uint32_t nowMOD = 0;
    if (autoCloseInWindow(&nowMOD)) {
        autoCloseTicker.attach_ms(60U * 1000U, checkAutoClose);
        ESP_LOGD(TAG, "AUTO-CLOSE: in window (now=%02u:%02u) — 60s recurring tick scheduled",
                 nowMOD / 60, nowMOD % 60);
    } else {
        uint32_t secs = autoCloseSecsUntilNextStart();
        // v31: route the wake-up through request_auto_close_reschedule
        // instead of calling update_auto_close_schedule directly. The
        // one-shot Ticker fires in esp_timer task context; if the
        // callback runs update_auto_close_schedule directly, it
        // self-detaches + reattaches the very Ticker that just fired —
        // the same FreeRTOS self-manipulation anti-pattern that crashed
        // SSEheartbeat in v22 (uxListRemove panic, no crash dump).
        // request_auto_close_reschedule just sets a flag; the actual
        // scheduler runs from service_timer_loop on the main task,
        // single-threaded, where detach+attach is safe.
        autoCloseTicker.once_ms((uint32_t)(secs * 1000U), request_auto_close_reschedule);
        // W44: sleep is capped at 30 min so DST transitions can't shift
        // the actual fire-time relative to localtime by ±1 h. Will
        // chain re-schedule until inside the window.
        ESP_LOGD(TAG, "AUTO-CLOSE: outside window (now=%02u:%02u) — sleeping %us (W44-capped, will re-evaluate)",
                 nowMOD / 60, nowMOD % 60, secs);
    }
}

// v23: request a re-schedule from any thread. Sets the flag; the
// actual update_auto_close_schedule() call happens in main-loop
// context via auto_close_drain_pending_reschedule(). Cheap and safe
// to call from web request handlers, Ticker callbacks, etc.
void request_auto_close_reschedule()
{
    // v36 (audit V3): release-store. Pairs with the acquire-load in
    // auto_close_drain_pending_reschedule. Tightens the discipline
    // established by Finding C (v32) for the three HomeKit deferred
    // flag pairs; this fourth flag was missed in that pass. Set from
    // SNTP task (F6 callback), loopTask (/setgdo), and esp_timer task
    // (auto-close one-shot Ticker wake) — three different contexts.
    __atomic_store_n(&autoCloseRescheduleRequested, true, __ATOMIC_RELEASE);
}

// v23: drain — called every main loop tick from service_timer_loop.
// If a reschedule was requested since last drain, run the actual
// scheduler. This serializes Ticker manipulation onto a single thread
// so the wrapper's internal state can't be corrupted by concurrent
// detach/attach from request handler vs. tick callback.
void auto_close_drain_pending_reschedule()
{
    if (!__atomic_load_n(&autoCloseRescheduleRequested, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&autoCloseRescheduleRequested, false, __ATOMIC_RELEASE);
    update_auto_close_schedule();
}

// Auto-close check — only runs while we're scheduled (i.e. autoClose=on
// AND we're either in window or ignoring the window). Skip-paths are
// silent — the only logs are state transitions (entering active phase
// when the door first opens) and the actual firing event.
static void checkAutoClose()
{
    bool isOpen = (garage_door.current_state == GarageDoorCurrentState::CURR_OPEN);
    if (!isOpen) return;                 // door not Open — nothing to do, silent
    if (autoCloseFiredThisCycle) return; // already fired this Open cycle, silent

    uint32_t nowMillis = millis();
    if (doorOpenedAtMillis == 0) {
        // Bootstrap: door was already Open at boot/enable; anchor the timer.
        doorOpenedAtMillis = nowMillis;
        ESP_LOGD(TAG, "AUTO-CLOSE: bootstrapping doorOpenedAtMillis=%u", nowMillis);
    }

    // Re-check the window on every tick — the 60s recurring tick runs
    // through the window and we need to stop firing when we cross the
    // closing edge. (The one-shot exit-of-window re-schedule is driven
    // by update_auto_close_schedule but we stop firing immediately too.)
    // v31: read from the Ticker-safe cache (refreshed at boot + on
    // settings save via comms_refresh_auto_close_config) instead of
    // hitting userConfig from this Ticker context — see audit #8.
    //
    // v38 (audit W3 + post-review fixup): the C++ memory model requires
    // acquire/release pairing on the SAME atomic object. The writer
    // (comms_refresh_auto_close_config) RELEASE-stores cachedAutoCloseEnabled
    // last; that store is what publishes the four RELAXED-stored sibling
    // values. checkAutoClose doesn't otherwise need to read Enabled (the
    // Ticker is detached before disable settles), but to make the
    // synchronization explicit AND match the writer's anchor object,
    // do a void ACQUIRE-load on cachedAutoCloseEnabled before the
    // RELAXED reads of the cache family. That ACQUIRE pairs with the
    // writer's RELEASE on the same object, so all four sibling values'
    // RELAXED stores happen-before the RELAXED loads below.
    (void)__atomic_load_n(&cachedAutoCloseEnabled, __ATOMIC_ACQUIRE);
    bool ignoreWindow = __atomic_load_n(&cachedAutoCloseIgnoreWindow, __ATOMIC_RELAXED);
    if (!ignoreWindow && !autoCloseInWindow(NULL)) {
        // v23: only re-schedule if NTP is actually synced. Without a
        // real wallclock the scheduler falls back to a 60s tick anyway,
        // so re-arming on every NTP-loss tick would just spam logs and
        // recursively detach/attach the same Ticker each minute.
        time_t now = time(NULL);
        if (now >= NTP_EPOCH_MIN) {
            // v23: route through the deferred-flag drain instead of
            // calling update_auto_close_schedule() directly from this
            // Ticker context. Avoids a race with web.cpp's settings-save
            // path also touching the Ticker.
            request_auto_close_reschedule();
        }
        return;
    }

    uint32_t openMinutes = (nowMillis - doorOpenedAtMillis) / 60000U;
    // v38 (audit W3): RELAXED — ACQUIRE was done on cachedAutoCloseIgnoreWindow above.
    uint32_t minMinutes = __atomic_load_n(&cachedAutoCloseMinutes, __ATOMIC_RELAXED);
    if (openMinutes < minMinutes) return; // not yet — silent

    ESP_LOGW(TAG, "AUTO-CLOSE: door open %u min (>= %u) %s — firing force-close",
             openMinutes, minMinutes,
             ignoreWindow ? "(ignoreWindow=on)" : "and in time window");
    autoCloseFiredThisCycle = true;
    // v43 (audit W32): cheap re-check immediately before firing. The Ticker
    // runs on esp_timer task; loopTask can transition the door out of
    // CURR_OPEN between this Ticker tick's earlier read of current_state
    // and the press fire. On Sec+1.0, a press on a now-CLOSED door
    // TOGGLES → door re-opens unintentionally. Bail silently if the door
    // has already moved. (Race window is tight; full atomic-discipline pass
    // on doorOpenedAtMillis / autoCloseFiredThisCycle deliberately deferred
    // — the audit doc explicitly prefers this cheap re-check.)
    if (garage_door.current_state != CURR_OPEN) return;
    // Was a fixed 3500 ms, whatever hold the user had configured.
    door_command_force_close(__atomic_load_n(&cachedAutoCloseHoldMs, __ATOMIC_RELAXED));
}

#else // USE_GDOLIB defined — no-op stubs, see the matching #else in comms.cpp.

void update_auto_close_schedule()        {}
void request_auto_close_reschedule()     {}
void auto_close_drain_pending_reschedule() {}

#endif // not USE_GDOLIB
