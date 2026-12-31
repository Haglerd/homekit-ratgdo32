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
 * Thomas Hagan...     https://github.com/tlhagan
 * Brandon Matthews... https://github.com/thenewwazoo
 * Jonathan Stroud...  https://github.com/jgstroud
 *
 * HomeKit health Ticker, self-healing watchdog and its config cache (ESP32).
 * Moved verbatim out of homekit.cpp (issue #169); shared state is declared in
 * homekit_internal.h.
 */

#ifdef ESP8266
#include <arduino_homekit_server.h>
#include <ESP8266WiFi.h>
#endif // ESP8266

// Ticker for periodic HomeKit health log
#include <Ticker.h>
#ifndef ESP8266
// v24: heap_caps_get_largest_free_block for fragmentation visibility
#include "esp_heap_caps.h"
#include "esp_timer.h"
#endif

// RATGDO project includes
#include "ratgdo.h"
#include "config.h"
#include "comms.h"
#include "homekit.h"
#include "web.h"
#include "softAP.h"
#include "led.h"
#include "provision.h"
#include "instrumentation.h"
#include "log_rate_limit.h"

#ifdef RATGDO32_DISCO
#include "vehicle.h"
#endif
#ifdef USE_GDOLIB
#include "gdo.h"
#else
#include "drycontact.h"
#endif
#include "homekit_internal.h"

#ifndef ESP8266

// Logger tag (same as homekit.cpp, so log lines are unchanged)
static const char *TAG = "ratgdo-homekit";

// codebase-audit-20260517-002: homekitHealthTicker is re-armed from two
// task contexts (loopTask + esp_timer task). The Arduino Ticker wrapper's
// _timer pointer write/free is not atomic — spinlock the detach+attach
// pair. Boot-time arm in setup_homekit() is single-threaded — no lock.
static portMUX_TYPE healthTickerMux = portMUX_INITIALIZER_UNLOCKED;
// log-audit-010: adaptive sampler cadence — drops to a 30s interval when
// free heap falls below the watermark, holds fast for 5 min after recovery
// so we don't oscillate. Visibility for transient heap dips that hide
// between the default 180s samples (log-audit found heap_min ~6.4 KB on a
// 180s tick with no obvious upstream pressure event in the prior window).
//
// Threshold rationale:
//   * HEAP_WATERMARK = 20000 — well above SYSLOG_HEAP_FLOOR_BYTES (4096,
//     log.cpp) so we start fast-sampling BEFORE the syslog-floor kicks in
//     and we lose the network fan-out for diagnostic lines.
//   * INTERVAL_FAST_MS = 30000 — 6x finer than the default; still well
//     under any watchdog threshold (minutes).
//   * FAST_DURATION_MS = 300000 — 10 fast samples worth of trailing
//     visibility past recovery; prevents hysteresis flap if heap bounces
//     across the watermark.
constexpr uint32_t HOMEKIT_HEALTH_INTERVAL_FAST_MS = 30000;
// HOMEKIT_HEALTH_HEAP_WATERMARK declared in homekit.h (shared with the
// 1Hz loopTask caller in ratgdo.cpp). (codebase-audit-20260517-003)
constexpr uint32_t HOMEKIT_HEALTH_FAST_DURATION_MS = 300000;
// NOT static — web.cpp's /heap handler reads this (homekit.h) for the
// sampler_interval_ms field. Volatile + atomic ops because writes
// happen from esp_timer task (homekit_health_log Ticker callback)
// and reads happen from loopTask (HTTP handler dispatch).
volatile uint32_t currentHealthIntervalMs = HOMEKIT_HEALTH_INTERVAL_MS;
// fastModeEntryMs and lastTickMs are written from BOTH the in-callback
// adaptive block in homekit_health_log() (esp_timer task) AND the .84
// helper homekit_health_arm_fast_mode_if_low() (loopTask). 64-bit stores
// are not atomic on Xtensa at the C-abstract-machine level — torn r/w
// across these two task contexts is possible. All accesses go through
// __atomic_load_n / __atomic_store_n with acquire/release semantics.
// (codebase-audit-20260517-001)
//
// lastTickMs is also zeroed by the helper and the in-callback re-arm
// path so the first sample after a cadence transition reports
// tickDrift=0 instead of garbage against the old-cadence reference
// (log-audit-20260517-002).
static volatile _millis_t fastModeEntryMs = 0;
static volatile _millis_t lastTickMs      = 0;

// log-audit-20260520-001: Ticker arm-failure observability + retry state.
// All three counters are written from BOTH task contexts (loopTask arm-fast
// helper, esp_timer-task adaptive helper, loopTask deferred retry below)
// under healthTickerMux — same critical section as detach+attach. Web /heap
// handler reads them under the same lock. armCount uses uint32 because slow-
// cadence (180s) re-arms can accumulate >1000 over a 7-day uptime; uint16
// would wrap. Heap delta: 4+4+1 = 9 B static.
volatile uint32_t  homekitHealthTicker_armCount        = 0;
volatile uint32_t  homekitHealthTicker_lastArmFailedMs = 0;
// NOT static — read directly from service_timer_loop (loopTask 1Hz fast
// path) without the spinlock. Volatile + monotonic transitions make the
// unlocked read race-safe.
volatile bool homekitHealthTicker_armFailed = false;

// log-audit-20260520-001: gate the detach+attach pair when largest free
// block is too small to fit an esp_timer struct (~70 B observed; 256 gives
// allocator-overhead + fragmentation headroom). Hitting this skips the
// cadence change; the existing ticker keeps firing at its prior interval.
constexpr uint32_t HOMEKIT_HEALTH_TICKER_REARM_MIN_BLOCK = 256;
// At most one "retrying Ticker arm" warning per this long.
constexpr uint32_t HOMEKIT_HEALTH_RETRY_LOG_MS = 60000;

// Self-healing watchdog. Settings cached at boot + on settings-save
// (via homekit_refresh_watchdog_config) — Ticker callback reads cached
// values, no userConfig mutex inside the callback. Recovery escalation
// when enabled: mDNS refresh first, then WiFi reconnect (~3-5s outage).
// After both attempts we stop and wait for a HAP read
// — no auto-reboot, that's too disruptive for a daemon to do on its own.
// The counters and flag below are written on loopTask (reset in
// homekit_refresh_watchdog_config) and read/written on the esp_timer task
// (homekit_health_log): volatile like the hkCfg* cache below.
static volatile uint8_t  hkRecoverAttempts   = 0;
static volatile bool     hkGaveUpLogged      = false; // "giving up" already logged this episode
static volatile uint8_t  hkLastHintLevel     = 0; // 0=none, 1=QUIET, 2=STALE, 3=LIKELY_NR
// Require N consecutive healthy ticks (last_hap_read_ago < quietSecs)
// before clearing hkRecoverAttempts. At the 180s tick cadence, N=3 is
// ≥9 min of sustained healthy reads — past typical hub flap intervals.
constexpr uint8_t  HK_HEALTHY_TICKS_TO_RESET = 3;
// log-audit-002: bumped from uint8_t to uint32_t. The counter is now
// always-on (incremented every healthy tick regardless of whether
// auto-recover is enabled or whether a recovery attempt is pending),
// so it can climb above 255 on long healthy uptimes — wrap-to-zero
// would falsely look like "back to unhealthy" in the diag-hk line.
static volatile uint32_t hkConsecutiveHealthyTicks = 0;

// Cached watchdog config. Refreshed at boot in setup_homekit and on
// settings save via homekit_refresh_watchdog_config(). Read in the
// Ticker callback without taking a mutex.
static volatile bool     hkCfgEnabled       = false;
static volatile uint32_t hkCfgRecoverSecs   = 1800;
static volatile uint32_t hkCfgQuietSecs     = 300;
static volatile uint32_t hkCfgStaleSecs     = 900;
static volatile uint32_t hkCfgLikelyNRSecs  = 1800;
// v34: gate periodic 180s diagnostic state-dump + post-action narration
// behind this toggle. Default OFF. See HK_DIAG_LOG macro below.
volatile bool     hkCfgVerboseLogs   = false;

void homekit_refresh_watchdog_config()
{
    // v38 (audit W3): release/acquire ordering pair. Writers run on
    // loopTask (settings-save / boot bootstrap); readers run on
    // esp_timer Ticker (homekit_health_log every 180s). Same pattern
    // as cachedAutoClose* in comms.cpp — RELEASE on the LAST store,
    // RELAXED on earlier stores; reader does ACQUIRE on the same flag
    // first then RELAXED on the rest. hkCfgEnabled is the natural
    // ordering anchor because the reader (homekit_health_log) tests
    // it first to gate auto-recover behavior.
    __atomic_store_n(&hkCfgRecoverSecs,  userConfig->getHKAutoRecoverSecs(),  __ATOMIC_RELAXED);
    __atomic_store_n(&hkCfgQuietSecs,    userConfig->getHKHintQuietSecs(),    __ATOMIC_RELAXED);
    __atomic_store_n(&hkCfgStaleSecs,    userConfig->getHKHintStaleSecs(),    __ATOMIC_RELAXED);
    __atomic_store_n(&hkCfgLikelyNRSecs, userConfig->getHKHintLikelyNRSecs(), __ATOMIC_RELAXED);
    __atomic_store_n(&hkCfgVerboseLogs,  userConfig->getHKVerboseLogs(),      __ATOMIC_RELAXED);
    // v23: reset hint-level + recovery-attempts state when thresholds
    // change. Both are only meaningful relative to the active thresholds.
    // Without these resets, lowering the trigger threshold mid-episode
    // would skip the cheap mDNS-refresh attempt (recovery counter still
    // says "1 attempt already used"), and toggling the watchdog off→on
    // would carry over a stale level/counter from before. Wipe the
    // slate so each settings change is a fresh start.
    //
    // v40 (audit W17): MUST be reset BEFORE the RELEASE-store on
    // hkCfgEnabled below. Pre-v40 these were reset AFTER the release-
    // store, so a Ticker tick that observed `hkCfgEnabled=true` (just-
    // refreshed) could still observe stale `hkRecoverAttempts` /
    // `hkLastHintLevel` / `hkConsecutiveHealthyTicks` for one tick.
    // Reordering moves them under the release-store's publication
    // umbrella — when a reader observes the new hkCfgEnabled value,
    // it also observes the freshly-cleared counters.
    hkLastHintLevel             = 0;
    hkRecoverAttempts           = 0;
    hkGaveUpLogged              = false;
    hkConsecutiveHealthyTicks   = 0;
    __atomic_store_n(&hkCfgEnabled,      userConfig->getHKAutoRecover(),      __ATOMIC_RELEASE);
    HK_DIAG_LOG("HomeKit watchdog config refreshed: enabled=%d trigger=%us hints=%u/%u/%u",
                (int)__atomic_load_n(&hkCfgEnabled,      __ATOMIC_RELAXED),
                (unsigned)__atomic_load_n(&hkCfgRecoverSecs,  __ATOMIC_RELAXED),
                (unsigned)__atomic_load_n(&hkCfgQuietSecs,    __ATOMIC_RELAXED),
                (unsigned)__atomic_load_n(&hkCfgStaleSecs,    __ATOMIC_RELAXED),
                (unsigned)__atomic_load_n(&hkCfgLikelyNRSecs, __ATOMIC_RELAXED));
}

#ifndef ESP8266
// Forward declaration: homekit_health_update_adaptive_cadence re-arms the
// Ticker with homekit_health_log as the callback, but the callback is
// defined below this helper. (codebase-audit-20260517-005)
void homekit_health_log();

// log-audit-010: adaptive cadence — react to transient heap dips that
// hide between 180s ticks. Below the watermark we sample every 30s for
// up to 5 min after recovery; otherwise we hold the default 180s.
//
// Context: this runs in the esp_timer task (arduino-esp32 Ticker
// dispatches there — see v43/audit-W18 comment in homekit_health_log).
// detach() + attach_ms() from within the callback re-arms the underlying
// esp_timer via esp_timer_stop / esp_timer_start_periodic. The IDF
// calls are task-safe, but the Ticker wrapper's _timer pointer
// write/free is not — the detach+attach pair below is spinlock-
// guarded (healthTickerMux) against the loopTask helper
// homekit_health_arm_fast_mode_if_low(). (codebase-audit-20260517-002)
//
// All deltas unsigned (uint64_t cast); never (int32_t)(now - past) —
// _millis_t is int64 on ESP32 so a cross-callback delta math bug here
// would not be a 25-day rollover but a stricter signedness audit.
//
// codebase-audit-20260517-005: extracted from homekit_health_log to keep
// the entry-point callback below ~240 LoC. Pairs with the loopTask-side
// homekit_health_arm_fast_mode_if_low() helper. Pure mechanical move —
// runs in the same esp_timer task context as before.

// log-audit-20260520-001: centralizes the guarded detach+attach+verify
// sequence used by both task contexts. Caller must hold healthTickerMux
// across the entire call. Returns true on success, false on arm failure.
static bool homekit_health_ticker_rearm_locked(uint32_t intervalMs)
{
    homekitHealthTicker.detach();
    homekitHealthTicker.attach_ms(intervalMs, homekit_health_log);
    if (homekitHealthTicker.active())
    {
        homekitHealthTicker_armCount++;
        homekitHealthTicker_armFailed = false;
        return true;
    }
    homekitHealthTicker_armFailed       = true;
    homekitHealthTicker_lastArmFailedMs = (uint32_t)_millis();
    return false;
}

static void homekit_health_update_adaptive_cadence(uint32_t freeHeapNow)
{
    _millis_t now = _millis();
    // Single acquire-load snapshot — used for both the duration check
    // and the !=0 guard so we evaluate against one consistent value
    // even if loopTask races a write between the two reads.
    // (codebase-audit-20260517-001)
    _millis_t fastModeEntry_snapshot = __atomic_load_n(&fastModeEntryMs, __ATOMIC_ACQUIRE);
    uint32_t desired;
    if (freeHeapNow < HOMEKIT_HEALTH_HEAP_WATERMARK)
    {
        // Below watermark — (re-)enter fast mode and refresh the
        // hold timer. Re-arming on every tick while we're under
        // pressure means recovery is measured from the LAST dip,
        // not the first.
        __atomic_store_n(&fastModeEntryMs, now, __ATOMIC_RELEASE);
        desired = HOMEKIT_HEALTH_INTERVAL_FAST_MS;
    }
    else if (fastModeEntry_snapshot != 0 &&
             (uint64_t)(now - fastModeEntry_snapshot) < (uint64_t)HOMEKIT_HEALTH_FAST_DURATION_MS)
    {
        // Heap recovered but we're still inside the trailing-visibility
        // window. Hold fast.
        desired = HOMEKIT_HEALTH_INTERVAL_FAST_MS;
    }
    else
    {
        // Fully out of fast mode — clear the entry timestamp so the
        // next dip cleanly re-triggers the fast-mode window from
        // its own first-tick timestamp.
        __atomic_store_n(&fastModeEntryMs, (_millis_t)0, __ATOMIC_RELEASE);
        desired = HOMEKIT_HEALTH_INTERVAL_MS;
    }

    uint32_t current = __atomic_load_n(&currentHealthIntervalMs, __ATOMIC_RELAXED);
    if (desired != current)
    {
        HK_DIAG_LOG("HomeKit health sampler cadence: %lu ms -> %lu ms (free_heap=%lu)",
                    (unsigned long)current,
                    (unsigned long)desired,
                    (unsigned long)freeHeapNow);
        __atomic_store_n(&currentHealthIntervalMs, desired, __ATOMIC_RELAXED);
        // Re-arm under the new cadence. Safe from within the
        // callback (see context note above). Zero lastTickMs so the
        // first sample after the transition reports tickDrift=0
        // rather than (newInterval - oldInterval) garbage.
        // (log-audit-20260517-002)
        __atomic_store_n(&lastTickMs, (_millis_t)0, __ATOMIC_RELEASE);
        // log-audit-20260520-001: skip the re-arm if the largest free block
        // can't fit an esp_timer struct — failed esp_timer_create would leave
        // the Ticker dead. Better to keep firing at the old interval and
        // re-evaluate next callback.
        size_t lfb = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
        if (lfb < HOMEKIT_HEALTH_TICKER_REARM_MIN_BLOCK)
        {
            ESP_LOGW(TAG, "HomeKit health: skipping cadence re-arm (largest_free=%uB < %uB), keeping interval=%lums",
                     (unsigned)lfb,
                     (unsigned)HOMEKIT_HEALTH_TICKER_REARM_MIN_BLOCK,
                     (unsigned long)current);
            __atomic_store_n(&currentHealthIntervalMs, current, __ATOMIC_RELAXED);
        }
        else
        {
            taskENTER_CRITICAL(&healthTickerMux);
            bool ok = homekit_health_ticker_rearm_locked(desired);
            taskEXIT_CRITICAL(&healthTickerMux);
            if (!ok)
            {
                ESP_LOGE(TAG, "HomeKit health: Ticker arm FAILED (in-callback adaptive, desired=%lums, largest_free=%uB) — deferred-retry armed",
                         (unsigned long)desired, (unsigned)lfb);
                __atomic_store_n(&currentHealthIntervalMs, current, __ATOMIC_RELAXED);
            }
        }
    }
}
#endif

// homekit_health_log() watchdog part: tiered no-read hints, healthy-tick
// streak and the auto-recover escalation. esp_timer task (health Ticker).
// Always inlined so the Ticker callback's stack use is unchanged.
__attribute__((always_inline)) static inline void homekit_watchdog_tick(int32_t lastReadAgo, size_t paired_controllers)
{
    // Self-healing watchdog. Trigger only when:
    //   * we've seen a HAP read at least once (lastReadAgo > 0) — so
    //     we don't fire on a brand-new boot with no controllers paired
    //   * iOS has been quiet longer than the recovery threshold
    //   * WiFi is up and we have at least one paired controller
    //   * we haven't already exhausted recovery attempts this episode
    // Recovery escalation: mDNS refresh first (cheapest, ~1s, no
    // outage), then WiFi reconnect (heavier, ~3-5s outage). After
    // both attempts we stop and wait for a HAP read
    // (which resets the counter) — no auto-reboot, that's too
    // disruptive for a daemon to do on its own.
    // v22: read cached values (refreshed at boot + on settings-save)
    // instead of taking the userConfig mutex inside this Ticker callback.
    // v38 (audit W3): ACQUIRE on hkCfgEnabled pairs with the RELEASE
    // store in homekit_refresh_watchdog_config. Synchronizes-with the
    // four RELAXED stores from the writer; the rest of these reads
    // can be RELAXED.
    const bool     hkEnabled      = __atomic_load_n(&hkCfgEnabled,      __ATOMIC_ACQUIRE);
    const uint32_t hkRecoverSecs  = __atomic_load_n(&hkCfgRecoverSecs,  __ATOMIC_RELAXED);
    const uint32_t hkQuietSecs    = __atomic_load_n(&hkCfgQuietSecs,    __ATOMIC_RELAXED);
    const uint32_t hkStaleSecs    = __atomic_load_n(&hkCfgStaleSecs,    __ATOMIC_RELAXED);
    const uint32_t hkLikelyNRSecs = __atomic_load_n(&hkCfgLikelyNRSecs, __ATOMIC_RELAXED);

    // Tiered diagnostic hints — ALWAYS logged regardless of whether
    // auto-recover is enabled. Lets the user observe how silent
    // their iOS hub gets during normal operation, so they can pick
    // an informed threshold before enabling auto-recover.
    if (lastReadAgo > 0 && paired_controllers > 0)
    {
        uint8_t newLevel = 0;
        if (lastReadAgo > (int32_t)hkLikelyNRSecs)     newLevel = 3;
        else if (lastReadAgo > (int32_t)hkStaleSecs)   newLevel = 2;
        else if (lastReadAgo > (int32_t)hkQuietSecs)   newLevel = 1;

        // Only emit a hint when crossing INTO a higher level (don't
        // spam every 60s while sitting at the same level).
        if (newLevel > hkLastHintLevel)
        {
            const char *label = "";
            switch (newLevel) {
                case 1: label = "iOS extended idle — could be normal hub idle, watch the trend"; break;
                case 2: label = "iOS gone quiet — possibly stale, hub may be drifting toward No Response"; break;
                case 3: label = "iOS silent — likely No Response on hub side, manual Reconnect or Refresh mDNS may help"; break;
            }
            ESP_LOGW(TAG, "HomeKit watchdog hint: %s (last_hap_read_ago=%ds, threshold-level=%u)",
                     label, lastReadAgo, newLevel);
            hkLastHintLevel = newLevel;
        }
        else if (newLevel < hkLastHintLevel && lastReadAgo < (int32_t)hkQuietSecs)
        {
            // Crossed back below the lowest hint threshold — quiet phase ended.
            ESP_LOGI(TAG, "HomeKit watchdog hint: HAP reads resumed (last_hap_read_ago=%ds), recovering from level %u", lastReadAgo, hkLastHintLevel);
            hkLastHintLevel = 0;
        }
    }

    // log-audit-002: track consecutive healthy ticks UNCONDITIONALLY
    // (independent of hkAutoRecover and of any active recovery state).
    // Pre-fix the increment was nested inside `else if (hkRecoverAttempts > 0)`
    // — with auto-recover disabled (default), `hkRecoverAttempts` stays 0
    // forever, so the counter never moved and the diag-hk line falsely
    // reported `hkHealthyTicks=0` even when HomeKit was clearly working.
    // The recover-counter clear logic still gates on `hkRecoverAttempts > 0`
    // (no-op when there's nothing to clear), but the streak is always
    // observable in diag-hk now.
    const bool healthyTick = (lastReadAgo > 0 && lastReadAgo < (int32_t)hkQuietSecs);
    if (healthyTick)
    {
        hkConsecutiveHealthyTicks = hkConsecutiveHealthyTicks + 1; // not ++: deprecated on volatile
    }
    else
    {
        hkConsecutiveHealthyTicks = 0;
    }

    // Auto-recover ACTIONS — only run if explicitly enabled. Defaults
    // ship disabled; the hints above run unconditionally so the user
    // can decide whether to enable based on real-world data.
    // F5: inhibited during OTA — a WiFi cycle mid-upload aborts the
    // transfer and falls into the rollback path.
    if (hkEnabled &&
        !firmware_update_in_progress() &&
        lastReadAgo > (int32_t)hkRecoverSecs &&
        WiFi.isConnected() &&
        paired_controllers > 0)
    {
        if (hkRecoverAttempts == 0)
        {
            ESP_LOGW(TAG, "HomeKit auto-recover (1/2): no HAP read in %ds, requesting mDNS refresh", lastReadAgo);
            // v31: defer through main-loop drain. updateDatabase() from
            // esp_timer task is the same anti-pattern audit #7b flags
            // for the web handlers.
            homekit_request_refresh_mdns(DEFERRED_REASON_WATCHDOG);
            hkRecoverAttempts = 1;
        }
        else if (hkRecoverAttempts == 1)
        {
            ESP_LOGW(TAG, "HomeKit auto-recover (2/2): mDNS refresh didn't help, cycling WiFi (last_hap_read_ago=%ds)", lastReadAgo);
            // v24: defer the cycle — homekit_force_reconnect blocks
            // ~750ms which would stall every other Ticker callback.
            homekit_request_reconnect(DEFERRED_REASON_WATCHDOG);
            hkRecoverAttempts = 2;
        }
        else if (!hkGaveUpLogged)
        {
            hkGaveUpLogged = true;
            ESP_LOGW(TAG, "HomeKit auto-recover: still no HAP read after %d attempts; giving up (user reboot may be required)", hkRecoverAttempts);
        }
    }
    else if (hkRecoverAttempts > 0 && hkConsecutiveHealthyTicks >= HK_HEALTHY_TICKS_TO_RESET)
    {
        // v31: require N consecutive healthy ticks before clearing the
        // recovery counter. A single sporadic read inside the trailing
        // window of one tick (pre-v31 logic) is not enough — a flapping
        // hub could re-arm the watchdog indefinitely.
        // log-audit-002: streak is now tracked above, independent of this
        // branch. Don't reset the streak counter on clear — it keeps
        // representing "consecutive healthy ticks" for diag visibility.
        ESP_LOGI(TAG, "HomeKit auto-recover: %u consecutive healthy ticks (last_hap_read_ago=%ds), clearing recovery counter",
                 (unsigned)hkConsecutiveHealthyTicks, lastReadAgo);
        hkRecoverAttempts = 0;
        hkGaveUpLogged = false;
    }
}

void homekit_health_log()
{
    if (rebooting) return;
    // v55: bail early during OTA. helperUpdateUnderway calls
    // "Shutdown HomeKit and GDO communications" which tears down
    // HomeSpan tasks (freeing the autoPoll task TCB). This Ticker
    // keeps firing every 3 min on a separate timer. If it fires
    // mid-OTA, homeSpan.getAutoPollTask() at line 677 returns a
    // stale pointer to the freed TCB and the subsequent
    // uxTaskGetStackHighWaterMark dereferences it → LoadProhibited
    // panic in esp_timer task. Verified via the v52 crash log:
    // crashed at 80% upload, addr2line resolved to homekit.cpp:679
    // calling prvTaskCheckFreeStackSpace on the stale apTask.
    // Same pattern as the audit's W20 fix that defers other drains
    // during OTA. Health logging resumes naturally after the
    // post-OTA reboot.
    if (firmware_update_in_progress()) return;
    int rssi = WiFi.isConnected() ? WiFi.RSSI() : 0;
    const char *wifiState = WiFi.isConnected() ? "connected" : "disconnected";
    // v24: read the cached count instead of iterating HomeSpan's list
    // from Ticker context (avoids second mutex surface).
    size_t paired_controllers = pairedControllersCount;
    uint32_t nowSec = (uint32_t)(_millis() / 1000);
    // If hapLastReadSec is 0 we've never seen a read since boot.
    // Otherwise log seconds since last read — the smoking gun for
    // "No Response" diagnosis. If this number keeps growing while WiFi
    // is connected and paired_controllers > 0, the hub stopped talking.
    int32_t lastReadAgo = hapLastReadSec ? (int32_t)(nowSec - hapLastReadSec) : -1;
    // Instrumentation snapshot for the periodic diag log:
    //   logMtxMaxWaitMs : max log mutex wait this 180s window (climbing
    //                     pre-freeze = wedged SSE subscriber blocking
    //                     the broadcast)
    //   sseSlowWrites   : SSE writes > CLIENT_SLOW_WRITE_MS since boot
    //   tickDriftMs     : cadence drift vs expected 180s (positive growth
    //                     = esp_timer task starved)
    //   maxAllocBlock   : largest contiguous heap (gap from freeHeap =
    //                     fragmentation buildup)
    // lastTickMs is file-scope (volatile _millis_t, see declaration near
    // currentHealthIntervalMs) so the .84 helper and the in-callback
    // re-arm path can zero it after a cadence transition. The drift
    // expected-interval is read from the currently-armed cadence rather
    // than the static slow-mode constant — otherwise the first sample
    // after a fast-mode arm reports a -150000ms artifact
    // (30000 actual - 180000 expected). (log-audit-20260517-002)
    int32_t tickDriftMs = 0;
    _millis_t lastTickSnapshot = __atomic_load_n(&lastTickMs, __ATOMIC_ACQUIRE);
    if (lastTickSnapshot) {
        uint32_t armedInterval = __atomic_load_n(&currentHealthIntervalMs, __ATOMIC_RELAXED);
        tickDriftMs = (int32_t)((int64_t)(_millis() - lastTickSnapshot) - (int64_t)armedInterval);
    }
    __atomic_store_n(&lastTickMs, _millis(), __ATOMIC_RELEASE);
    // Instrumentation counters (W41: declarations in src/instrumentation.h):
    //   logMtxMaxWaitMs      : max log mutex wait, see log.cpp
    //   sseSlowWrites        : SSE writes > CLIENT_SLOW_WRITE_MS since boot
    //   sseBufferFullSkips   : cumulative lwIP-send-buffer-full skips since
    //                          boot (flow-control diagnostic; trend matters
    //                          more than absolute).
    //   sseSlotsAlloc        : live count refreshed by sweep_sse_orphans.
    //   sseOrphansReaped     : per-window counter, atomic-exchange-zeroed
    //                          below.
    //   statusJsonPeakLen    : MH6 — peak JSON length this window. Inform
    //                          future STATUS_JSON_BUFFER_SIZE retune
    //                          decision in v34.
    uint32_t mtxWait     = __atomic_exchange_n(&logMtxMaxWaitMs,    0u, __ATOMIC_RELAXED);
    uint32_t sseReaped   = __atomic_exchange_n(&sseOrphansReaped,   0u, __ATOMIC_RELAXED);
    uint32_t jsonPeak    = __atomic_exchange_n(&statusJsonPeakLen,  0u, __ATOMIC_RELAXED);
    uint32_t sseAlloc = sseSlotsAlloc;
#ifndef ESP8266
    size_t maxAllocBlock = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
#else
    size_t maxAllocBlock = 0; // ESP8266: heap_caps API not available
#endif
    // Stack high-water-mark per task (BYTES — ESP-IDF wrapper returns
    // bytes natively, unlike vanilla FreeRTOS which returns words).
    // Trending toward zero indicates near-overflow. loopTask handle
    // captured at setup_homekit so this Ticker-context query gets the
    // right task (NULL would return the timer service task = us).
    uint32_t loopHWM   = loopTaskHandleForHWM
                          ? (uint32_t)uxTaskGetStackHighWaterMark(loopTaskHandleForHWM)
                          : 0;
    // v43 (audit W18): arduino-esp32 Ticker dispatches via esp_timer task —
    // current task IS the timer task here. xTaskGetHandle("Tmr Svc") still
    // resolves but points at the FreeRTOS Tmr Svc daemon, which on
    // arduino-esp32 has minimal traffic; the HWM logged here would be that
    // unrelated task's HWM, not the esp_timer task running this Ticker.
    // Keep the variable name and the `tmrHWM=` log key to avoid breaking
    // external grep/log-tooling.
    TaskHandle_t tmrSvc = xTaskGetCurrentTaskHandle();
    uint32_t tmrSvcHWM  = tmrSvc
                          ? (uint32_t)uxTaskGetStackHighWaterMark(tmrSvc)
                          : 0;
    TaskHandle_t apTask = homeSpan.getAutoPollTask();
    uint32_t apHWM      = apTask
                          ? (uint32_t)uxTaskGetStackHighWaterMark(apTask)
                          : 0;

    // v31: split into two ESP_LOGI calls because the combined line
    // exceeds LINE_BUFFER_SIZE=256 (the original line was already
    // being truncated mid-token at sseOrphansReaped). Line 1 keeps
    // the wifi/heap/uptime/HomeKit-state snapshot; line 2 carries
    // the SSE + watchdog + stack diagnostics. Both well under 256.
    HK_DIAG_LOG("HomeKit health: wifi=%s rssi=%ddBm heap=%lu maxBlock=%lu uptime=%us paired=%s controllers=%u last_hap_read_ago=%ds",
                wifiState,
                rssi,
                (unsigned long)esp_get_free_heap_size(),
                (unsigned long)maxAllocBlock,
                nowSec,
                isPaired ? "yes" : "no",
                (unsigned)paired_controllers,
                lastReadAgo);
    // Split into two diag lines (combined > LINE_BUFFER_SIZE=256).
    // diag-sse: SSE pipeline + log-mutex pressure indicators.
    // diag-hk:  watchdog state + stack HWMs + tick cadence drift.
    HK_DIAG_LOG("HomeKit diag-sse: logMtxMaxWait=%ums sseSlowWrites=%u sseBufferFullSkips=%u sseSlotsAlloc=%u sseOrphansReaped=%u jsonPeak=%uB syslogDrops=%u",
                (unsigned)mtxWait,
                (unsigned)sseSlowWrites,
                (unsigned)sseBufferFullSkips,
                (unsigned)sseAlloc,
                (unsigned)sseReaped,
                (unsigned)jsonPeak,
                (unsigned)__atomic_load_n(&syslogDrops, __ATOMIC_RELAXED));
    // v.92 adds `minFreeEver` — `esp_get_minimum_free_heap_size()` is
    // the IDF intrinsic all-time lowest free-heap reading, updated by
    // the allocator on every alloc/free with no sampling resolution
    // limit. The 1Hz Ticker can miss sub-second spikes (e.g. TLS
    // handshake transients) that the intrinsic does NOT miss — `/heap`
    // already exposes it, but plotting the diag-hk timeseries lets us
    // watch it for slope vs steady-state without HTTP polling. If the
    // device panics in `tiT` again (log-audit-20260527-001 / #156:
    // heap-OOM via lwIP memp_malloc since arduino-esp32 lwIP runs
    // with MEMP_MEM_MALLOC=1, so all "lwIP pools" come from the
    // regular heap), the next pre-crash diag-hk line tells us how
    // close we were already running to zero.
    uint32_t minFreeEver  = 0;
    int32_t  minFreeDelta = 0;
#ifndef ESP8266
    minFreeEver = (uint32_t)esp_get_minimum_free_heap_size();
    // v.93 (log-audit-20260527-001 / #156): minFreeEver is the all-time
    // heap floor — it only ever decreases. The signed delta vs the prior
    // diag sample is therefore <= 0: a NEGATIVE value means the floor
    // dropped FURTHER this window (the general heap that lwIP's sys_timeo
    // mallocs draw from is still grazing deeper toward the tiT OOM), ZERO
    // means it has plateaued. Watching this slope across the diag-hk
    // timeseries distinguishes "still leaking" from "bounded" WITHOUT
    // waiting for a rare panic — the gap .92's one-shot minFreeEver left
    // open. Unsigned subtraction, cast to signed only for display (same
    // wrap-safe convention as tickDrift). This function runs only in the
    // esp_timer (Ticker) task, so lastMinFreeEver needs no cross-task
    // atomic. First sample (lastMinFreeEver==0) reports 0 to avoid a
    // bogus first-window jump.
    static uint32_t lastMinFreeEver = 0;
    if (lastMinFreeEver != 0)
    {
        minFreeDelta = (int32_t)(minFreeEver - lastMinFreeEver);
    }
    lastMinFreeEver = minFreeEver;
#endif
    HK_DIAG_LOG("HomeKit diag-hk: recoverAttempts=%u hintLevel=%u hkHealthyTicks=%u loopHWM=%uB tmrHWM=%uB apHWM=%uB tickDrift=%dms minFreeEver=%uB minFreeDelta=%dB",
                (unsigned)hkRecoverAttempts,
                (unsigned)hkLastHintLevel,
                (unsigned)hkConsecutiveHealthyTicks,
                (unsigned)loopHWM,
                (unsigned)tmrSvcHWM,
                (unsigned)apHWM,
                (int)tickDriftMs,
                (unsigned)minFreeEver,
                (int)minFreeDelta);

    homekit_watchdog_tick(lastReadAgo, paired_controllers);

#ifndef ESP8266
    // Adaptive cadence decision — extracted into a helper above to keep
    // this callback under ~240 LoC. (codebase-audit-20260517-005)
    homekit_health_update_adaptive_cadence(esp_get_free_heap_size());
#endif
}

#ifndef ESP8266
// log-audit-010 follow-up: 1Hz heap-watermark trigger. The .83 adaptive
// sampler only re-evaluates cadence at the 180s slow-mode tick — so a
// sub-180s heap dip (observed on .83 at 2026-05-16: free heap reached
// 3424 B and recovered before the next 180s sample) never arms fast
// mode. This helper is called from service_timer_loop on loopTask at
// 1Hz and arms fast cadence IMMEDIATELY when freeHeap < watermark,
// independent of the slow-mode poll. The existing in-callback adaptive
// block above continues to handle the "stay fast 5 min after recovery,
// then revert to slow" logic on each fast-mode sample — this helper
// only covers the *entry* path.
//
// Context: called from loopTask. Ticker detach/attach_ms calls into
// esp_timer_stop / esp_timer_start_periodic, which are safe from any
// task context (they take the esp_timer service lock). The Ticker
// wrapper's _timer pointer write/free is NOT atomic, however — the
// detach+attach pair below is spinlock-guarded (healthTickerMux)
// against the esp_timer-task in-callback re-arm. Both writers also
// use __atomic_store_n on currentHealthIntervalMs so there is no torn
// read for the /heap handler. (codebase-audit-20260517-002)
void homekit_health_arm_fast_mode_if_low(uint32_t freeHeap, uint32_t maxBlock)
{
    if (freeHeap >= HOMEKIT_HEALTH_HEAP_WATERMARK)
        return;
    uint32_t interval = __atomic_load_n(&currentHealthIntervalMs, __ATOMIC_RELAXED);
    if (interval == HOMEKIT_HEALTH_INTERVAL_FAST_MS)
    {
        // Already in fast mode — refresh the hold timer so the trailing
        // 5-min visibility window is measured from the LAST dip rather
        // than the first. Mirrors the in-callback "below watermark"
        // branch behavior. Atomic store for the cross-task writer.
        // (codebase-audit-20260517-001)
        __atomic_store_n(&fastModeEntryMs, _millis(), __ATOMIC_RELEASE);
        return;
    }
    // Heap below watermark in slow mode — arm fast cadence NOW, don't
    // wait for the next 180s slow-mode sample.
    __atomic_store_n(&fastModeEntryMs, _millis(), __ATOMIC_RELEASE);
    __atomic_store_n(&currentHealthIntervalMs, HOMEKIT_HEALTH_INTERVAL_FAST_MS, __ATOMIC_RELAXED);
    HK_DIAG_LOG("HomeKit health: heap-watermark trigger (free=%u maxBlock=%u < %u), arming fast cadence (%lu ms -> %lu ms)",
                (unsigned)freeHeap, (unsigned)maxBlock,
                (unsigned)HOMEKIT_HEALTH_HEAP_WATERMARK,
                (unsigned long)HOMEKIT_HEALTH_INTERVAL_MS,
                (unsigned long)HOMEKIT_HEALTH_INTERVAL_FAST_MS);
    // Zero lastTickMs so the FIRST sample after this cadence transition
    // reports tickDrift=0 instead of a stale-reference artifact (the
    // existing if (lastTickSnapshot) guard in homekit_health_log()
    // handles the zero case correctly). (log-audit-20260517-002)
    __atomic_store_n(&lastTickMs, (_millis_t)0, __ATOMIC_RELEASE);
    // log-audit-20260520-001: heap-pressure-guarded re-arm. This site fires
    // PRECISELY when free heap < 20KB — the highest-risk arm in the codebase.
    if (maxBlock < HOMEKIT_HEALTH_TICKER_REARM_MIN_BLOCK)
    {
        ESP_LOGW(TAG, "HomeKit health: skipping fast-cadence re-arm (largest_free=%uB < %uB), staying at slow interval",
                 (unsigned)maxBlock,
                 (unsigned)HOMEKIT_HEALTH_TICKER_REARM_MIN_BLOCK);
        __atomic_store_n(&currentHealthIntervalMs, HOMEKIT_HEALTH_INTERVAL_MS, __ATOMIC_RELAXED);
        return;
    }
    taskENTER_CRITICAL(&healthTickerMux);
    bool ok = homekit_health_ticker_rearm_locked(HOMEKIT_HEALTH_INTERVAL_FAST_MS);
    taskEXIT_CRITICAL(&healthTickerMux);
    if (!ok)
    {
        ESP_LOGE(TAG, "HomeKit health: Ticker arm FAILED (loopTask fast-mode entry, largest_free=%uB) — deferred-retry armed",
                 (unsigned)maxBlock);
        __atomic_store_n(&currentHealthIntervalMs, HOMEKIT_HEALTH_INTERVAL_MS, __ATOMIC_RELAXED);
    }
}

// log-audit-20260520-001: deferred-retry path for Ticker arm failures.
// Called from service_timer_loop on loopTask at 1Hz. No-op when armed
// healthy. Idempotent.
void homekit_health_retry_arm_if_failed(uint32_t freeHeap, uint32_t maxBlock)
{
    if (!homekitHealthTicker_armFailed)
        return;
    if (maxBlock < HOMEKIT_HEALTH_TICKER_REARM_MIN_BLOCK)
        return;
    uint32_t intervalToArm = __atomic_load_n(&currentHealthIntervalMs, __ATOMIC_RELAXED);

    // Rate-limit the retry-attempt warning to once per minute — the
    // retry itself runs every 1Hz, but emitting that log at 1Hz under
    // sustained heap pressure would flood syslog. Unsigned subtraction
    // is wraparound-safe per the codebase's unsigned-time-math convention.
    static uint32_t lastRetryLoggedMs = 0;
    uint32_t nowMs = (uint32_t)_millis();
    if (lastRetryLoggedMs == 0 || (nowMs - lastRetryLoggedMs) >= HOMEKIT_HEALTH_RETRY_LOG_MS)
    {
        ESP_LOGW(TAG, "HomeKit health: retrying Ticker arm (prior failure at %ums, free=%uB, largest_free=%uB, interval=%lums)",
                 (unsigned)homekitHealthTicker_lastArmFailedMs,
                 (unsigned)freeHeap,
                 (unsigned)maxBlock,
                 (unsigned long)intervalToArm);
        lastRetryLoggedMs = nowMs;
    }

    taskENTER_CRITICAL(&healthTickerMux);
    bool ok = homekit_health_ticker_rearm_locked(intervalToArm);
    taskEXIT_CRITICAL(&healthTickerMux);
    if (ok)
    {
        ESP_LOGI(TAG, "HomeKit health: Ticker re-armed successfully after prior failure");
        lastRetryLoggedMs = 0;  // reset so the next failure cycle logs immediately
    }
}

// log-audit-20260520-001: spinlock-protected accessor for /heap handler.
void homekit_health_ticker_get_status(bool *outActive, uint32_t *outArmCount, uint32_t *outLastFailedMs)
{
    taskENTER_CRITICAL(&healthTickerMux);
    bool a = homekitHealthTicker.active();
    uint32_t c = homekitHealthTicker_armCount;
    uint32_t f = homekitHealthTicker_lastArmFailedMs;
    taskEXIT_CRITICAL(&healthTickerMux);
    if (outActive)        *outActive        = a;
    if (outArmCount)      *outArmCount      = c;
    if (outLastFailedMs)  *outLastFailedMs  = f;
}
#endif

/****************************************************************************
 * HomeKit client connection log. Called from HomeSpan through
 * hap_client_log.patch and hap_heap_gate.patch, so the signatures here must
 * match the extern declarations in those patches.
 *
 * No lock: calls come from the HomeSpan poll task, except note_close during an
 * unpair from the web page (loopTask). That can at worst log a wrong or missing
 * reason just before the reboot. Clients are compared, never dereferenced.
 * Entries are keyed by the HAPClient address, not the socket number: a new
 * connection can reuse the number before the old one is reported closed.
 */
struct HapClientStat
{
    const void *client; // NULL = free slot
    const char *closeReason;
    uint32_t openedMs;
    uint32_t lastRequestMs;
    uint32_t requests;
    uint32_t refused; // polls that left a request unread because heap was low
    int number;
    char ip[40];
};
static HapClientStat hapClients[8];

static HapClientStat *hap_client_find(const void *client)
{
    for (HapClientStat &c : hapClients)
    {
        if (c.client == client) return &c;
    }
    return NULL;
}

static unsigned hap_clients_open()
{
    unsigned n = 0;
    for (const HapClientStat &c : hapClients)
    {
        if (c.client) n++;
    }
    return n;
}

void hap_client_opened(const void *client, int number, const char *ip)
{
    HapClientStat *c = hap_client_find(NULL);
    if (c)
    {
        *c = {};
        c->client = client;
        c->openedMs = c->lastRequestMs = (uint32_t)_millis();
        c->number = number;
        strlcpy(c->ip, ip, sizeof(c->ip));
    }
    ESP_LOGI(TAG, "HAP connect: client=%d ip=%s open=%u", number, ip, hap_clients_open());
}

void hap_client_request(const void *client)
{
    HapClientStat *c = hap_client_find(client);
    if (!c) return;
    c->requests++;
    c->lastRequestMs = (uint32_t)_millis();
}

// Counted, not logged: this runs with the heap nearly empty, on every poll.
void hap_client_refused(const void *client)
{
    HapClientStat *c = hap_client_find(client);
    if (c) c->refused++;
}

void hap_client_note_close(const void *client, const char *reason)
{
    HapClientStat *c = hap_client_find(client);
    if (c) c->closeReason = reason;
}

void hap_client_closed(const void *client, bool closedByUs, int err, bool verified)
{
    HapClientStat *c = hap_client_find(client);
    const char *by;
    const char *why;
    if (closedByUs && c && c->closeReason)
    {
        by = "ratgdo";
        why = c->closeReason;
    }
    else if (closedByUs)
    {
        // The Arduino client closes its own socket when a send fails, also when
        // the hub or the network had already dropped it, so do not blame a side.
        by = "unclear";
        why = "send or receive failed";
    }
    else if (err == 0)
    {
        by = "hub";
        why = "closed normally";
    }
    else
    {
        by = "network";
        why = (err == ECONNRESET) ? "reset by hub" : (err == ECONNABORTED) ? "aborted, no reply from hub" : "connection lost";
    }

    const uint32_t now = (uint32_t)_millis();
    if (c) c->client = NULL;
    ESP_LOGI(TAG, "HAP disconnect: client=%d ip=%s by=%s (%s, errno=%d) verified=%s age=%us idle=%us requests=%u refused=%u heap=%u open=%u",
             c ? c->number : -1, c ? c->ip : "?", by, why, closedByUs ? 0 : err, verified ? "yes" : "no",
             c ? (unsigned)((now - c->openedMs) / 1000) : 0,
             c ? (unsigned)((now - c->lastRequestMs) / 1000) : 0,
             c ? (unsigned)c->requests : 0,
             c ? (unsigned)c->refused : 0,
             (unsigned)esp_get_free_heap_size(), hap_clients_open());
}

#endif // not ESP8266
