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
 * Mitchell Solomon... https://github.com/mitchjs
 * Haglerd...          https://github.com/Haglerd  (2025-26: forceClose handler, auto-close timer, auto-double-press)
 *
 */

// Arduino includes
#include <Ticker.h>

// RATGDO project includes
#include "ratgdo.h"
#include "homekit.h"
#include "config.h"
#include "comms.h"
#include "led.h"

#ifdef USE_GDOLIB
#include "gdo.h"
#else // USE_GDOLIB
// v45 W45: EspSoftwareSerial declares two locals 'byte' / 'word' that
// shadow Arduino global typedefs. Vendored library — suppress -Wshadow
// only across the include rather than touch the dependency.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#include "SoftwareSerial.h"
#pragma GCC diagnostic pop
#include "Reader.h"
#include "secplus2.h"
#include "Packet.h"
#include "drycontact.h"
#endif // USE_GDOLIB

#ifdef ESP8266
#include "cQueue.h"
#endif // ESP8266

static const char *TAG = "ratgdo-comms";

bool comms_setup_done = false;

/********************************** LOCAL STORAGE *****************************************/
#ifndef USE_GDOLIB
struct __attribute__((aligned(4))) PacketAction
{
    Packet pkt;
    bool inc_counter;
    uint32_t delay;
};

// On ESP32 we use the FreeRTOS queues.  This is not available on our ESP8266 builds.
// Define inline functions here so that remaining code is cleaner.
#define COMMAND_QUEUE_SIZE 16
#ifdef ESP32
QueueHandle_t pkt_q;
#else
Queue_t pkt_q;
#endif // ESP32

inline bool txQueueCreate()
{
#ifdef ESP32
    pkt_q = xQueueCreate(COMMAND_QUEUE_SIZE, sizeof(PacketAction));
    return pkt_q != NULL;
#else
    return q_init(&pkt_q, sizeof(PacketAction), COMMAND_QUEUE_SIZE, FIFO, false) != NULL;
#endif
}

inline uint32_t txQueueCount()
{
#ifdef ESP32
    return (uint32_t)uxQueueMessagesWaiting(pkt_q);
#else
    return (uint32_t)q_getCount(&pkt_q);
#endif
}

inline bool txQueuePush(PacketAction *pkt)
{
#ifdef ESP32
    return xQueueSendToBack(pkt_q, pkt, 0) == pdTRUE;
#else
    return q_push(&pkt_q, pkt);
#endif
}

inline bool txQueuePeek(PacketAction *pkt)
{
#ifdef ESP32
    return xQueuePeek(pkt_q, pkt, 0) == pdTRUE;
#else
    return q_peek(&pkt_q, pkt);
#endif
}

inline bool txQueuePop(PacketAction *pkt)
{
#ifdef ESP32
    return xQueueReceive(pkt_q, pkt, 0) == pdTRUE;
#else
    return q_pop(&pkt_q, pkt);
#endif
}

// used by SEC+1.0
#ifdef ESP32
#define Sec1Serial Serial2
#else
#define Sec1Serial sw_serial
#endif

// used by SEC+2.0
SoftwareSerial sw_serial;

#endif // not USE_GDOLIB

// times in miliseconds
#define SECPLUS1_DIGITAL_WALLPLATE_TIMEOUT 15000
#define SECPLUS1_RX_MESSAGE_TIMEOUT 25
#define SECPLUS1_TX_WINDOW_OPEN 5
#define SECPLUS1_TX_WINDOW_CLOSE 200
#define SECPLUS1_TX_MINIMUM_DELAY 30
#define SECPLUS1_EMULATION_POLL_RATE 250
#define SECPLUS1_EMULATION_COMMS_TIMEOUT (5 * 1000)

#define SECPLUS2_TX_MINIMUM_DELAY 150

// Low 12 bits of every Sec+2.0 ID code we generate (device-class suffix);
// the high bits are random. Both ID-generation sites must use the same value.
#define SECPLUS2_DEVICE_CLASS_ID 0x539

// time(NULL) below this (Sep 2001) means SNTP has not set the clock yet.
#define NTP_EPOCH_MIN 1000000000

#define COMMS_STATUS_TIMEOUT (3 * 1000) // Allow 3 seconds to retrieve initial status
bool comms_status_done = false;
volatile bool doorStoppedWhileOpening = false;
static _millis_t comms_status_start = 0;
static _millis_t tx_minimum_delay = SECPLUS2_TX_MINIMUM_DELAY;
uint32_t doorControlType = 0;

// Wall panel sends GDO GetOpenings/GetBattery approx every 22hrs 55mins.
// That seems an awful long time, how about we do it every 55 minutes?
#define COMMS_CHECK_BATTERY (/*(22 * 60 * 60 * 1000) + */ (55 * 60 * 1000))

static bool is_0x37_panel = false;
/* Removing this section as testing with 398LM (a 0x37 wall panel) was never successful.
static bool door_moving = false;
*/

// For Time-to-close control
static const uint32_t TTCinterval = 250;
static uint32_t TTCiterations = 0;
static _millis_t TTCendTime = 0;
static Ticker TTCtimer = Ticker();
static Ticker callbackDelay = Ticker();
static Ticker checkDoorMoving = Ticker();
static Ticker checkDoorCompleted = Ticker();
bool TTCwasLightOn = false;
static Ticker builtInTTCcountdown = Ticker();
// Idle gap timer between the two press cycles of an auto-double-press
// force-close. Uses Ticker (not delayFnCall) because we want the gap to
// be quiet — no TTC light-flash spam during it. The TTC warning emits
// during the press HOLD via delayFnCall; between presses the comms
// stream returns to normal poll cadence.
static Ticker forceCloseGapTimer = Ticker();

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
static volatile uint32_t doorOpenedAtMillis = 0;
static volatile bool autoCloseFiredThisCycle = false;
static Ticker autoCloseTicker = Ticker();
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
static volatile uint32_t cachedAutoCloseHoldMs       = 3500;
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

void cancel_builtin_TTC_countdown()
{
    if (builtInTTCcountdown.active())
    {
        ESP_LOGI(TAG, "Ending automatic close countdown timer");
        // detach builtInTTCcountdown: explicit cancel of the per-second built-in
        // TTC ticker (not TTCtimer; does not alias the force-close press hold).
        builtInTTCcountdown.detach();
    }
    garage_door.builtInTTCremaining = 0;
    garage_door.builtInTTChold = false;
}

struct DoorHistory openHistory = {0};
struct DoorHistory closeHistory = {0};

uint32_t doorMedian(const uint32_t *arr, uint32_t n)
{
    static uint32_t cpy[DOOR_MAX_HISTORY];
    if (n == 0 || n > DOOR_MAX_HISTORY)
    {
        return 0;
    }
    else if (n == 1)
    {
        return arr[0];
    }
    else if (n == 2)
    {
        return (arr[0] + arr[1]) / 2;
    }
    else
    {
        // Insertion sort
        for (uint32_t i = 0; i < n; i++)
        {
            int32_t j = i - 1;
            while (j >= 0 && cpy[j] > arr[i])
            {
                cpy[j + 1] = cpy[j];
                j--;
            }
            cpy[j + 1] = arr[i];
        }
        // return median in the array
        if (n % 2 == 1)
        {
            // odd size array
            return cpy[n / 2];
        }
        else
        {
            // even size array
            return (cpy[(n / 2) - 1] + cpy[n / 2]) / 2;
        }
    }
}

// For forced recovery if cannot reach by IP address
struct ForceRecover force_recover;
#define force_recover_delay 3

// Initialize GDO communications
#ifdef USE_GDOLIB
static gdo_status_t gdo_status;

std::map<gdo_door_state_t, GarageDoorCurrentState> gdo_to_homekit_door_current_state = {
    {GDO_DOOR_STATE_UNKNOWN, (GarageDoorCurrentState)0xFF},
    {GDO_DOOR_STATE_OPEN, GarageDoorCurrentState::CURR_OPEN},
    {GDO_DOOR_STATE_CLOSED, GarageDoorCurrentState::CURR_CLOSED},
    {GDO_DOOR_STATE_STOPPED, GarageDoorCurrentState::CURR_STOPPED},
    {GDO_DOOR_STATE_OPENING, GarageDoorCurrentState::CURR_OPENING},
    {GDO_DOOR_STATE_CLOSING, GarageDoorCurrentState::CURR_CLOSING},
    {GDO_DOOR_STATE_MAX, (GarageDoorCurrentState)0xFF},
};

std::map<gdo_door_state_t, GarageDoorTargetState> gdo_to_homekit_door_target_state = {
    {GDO_DOOR_STATE_UNKNOWN, (GarageDoorTargetState)0xFF},
    {GDO_DOOR_STATE_OPEN, GarageDoorTargetState::TGT_OPEN},
    {GDO_DOOR_STATE_CLOSED, GarageDoorTargetState::TGT_CLOSED},
    {GDO_DOOR_STATE_STOPPED, (GarageDoorTargetState)0xFF},
    {GDO_DOOR_STATE_OPENING, (GarageDoorTargetState)0xFF},
    {GDO_DOOR_STATE_CLOSING, (GarageDoorTargetState)0xFF},
    {GDO_DOOR_STATE_MAX, (GarageDoorTargetState)0xFF},
};

std::map<gdo_lock_state_t, LockCurrentState> gdo_to_homekit_lock_current_state = {
    {GDO_LOCK_STATE_UNLOCKED, LockCurrentState::CURR_UNLOCKED},
    {GDO_LOCK_STATE_LOCKED, LockCurrentState::CURR_LOCKED},
    {GDO_LOCK_STATE_MAX, (LockCurrentState)0xFF},
};

std::map<gdo_lock_state_t, LockTargetState> gdo_to_homekit_lock_target_state = {
    {GDO_LOCK_STATE_UNLOCKED, LockTargetState::TGT_UNLOCKED},
    {GDO_LOCK_STATE_LOCKED, LockTargetState::TGT_LOCKED},
    {GDO_LOCK_STATE_MAX, (LockTargetState)0xFF},
};

#else // not USE_GDOLIB
/******************************* OBSTRUCTION SENSOR *********************************/

static bool get_obstruction_from_status = false;

struct obstruction_sensor_t
{
    uint32_t low_count = 0;        // count obstruction low pulses
    _millis_t last_asleep = 0;     // count time between high pulses from the obst ISR
    bool pin_ever_changed = false; // track if pin has ever changed from initial stat
} obstruction_sensor;

void IRAM_ATTR isr_obstruction()
{
    obstruction_sensor.low_count++;
}

// Becomes set from ISR / IRQ callback function.
static bool rxPending;
void IRAM_ATTR receiveHandler()
{
    rxPending = true;
}
/****************************************************************************
 * checks if there is any RX data in process of being received
 */
__attribute__((always_inline)) inline bool isRxPending()
{
    bool pending;
#ifdef ESP8266
    noInterrupts();
#else
    static portMUX_TYPE m_interruptsMux = portMUX_INITIALIZER_UNLOCKED;
    taskENTER_CRITICAL(&m_interruptsMux);
#endif
    // rxPending is set in ISR
    if ((pending = rxPending))
        rxPending = false;
#ifdef ESP8266
    interrupts();
#else
    taskEXIT_CRITICAL(&m_interruptsMux);
#endif
    return pending;
}

/****************************** COMMON SETTING *********************************/
#define MAX_COMMS_RETRY 10

/******************************* SECURITY 2.0 *********************************/
SecPlus2Reader reader;
uint32_t id_code = 0;
uint32_t rolling_code = 0;
#endif // USE_GDOLIB

uint32_t last_saved_code = 0;
#define MAX_CODES_WITHOUT_FLASH_WRITE 10

#ifndef USE_GDOLIB // the GDOLIB set_light/set_lock/door paths do not use these
// ---- command debounce (ported from upstream 882ab3d / d99b8df, adapted) ----
// Upstream uses plain bools that never expire; one lost TX would then block
// every later same-value request. Ours are 32-bit words (atomic on Xtensa)
// carrying a millis() stamp so they expire, and all age math is unsigned.
//   light/lock word: (ms & ~1u) | requestedValue, 0 = none.
static constexpr uint32_t LIGHT_LOCK_CMD_DEBOUNCE_MS = 3000;
static volatile uint32_t lightCmdPending = 0;
static volatile uint32_t lockCmdPending = 0;
// Door: millis() stamp of the last door_command() that went out, 0 = none.
// A second door command is dropped until the door reports a real current-state
// change (cleared in update_door_state) or DOOR_CMD_DEBOUNCE_MS elapses.
// 3000 > the 1.65-1.93 s press->transition measured on the Sec+1.0 home unit.
// door_command() runs on three tasks (HomeSpan, loopTask, esp_timer), so this
// word is only ever touched through __atomic_* (CAS to claim on ESP32).
static constexpr uint32_t DOOR_CMD_DEBOUNCE_MS = 3000;
static volatile uint32_t doorCmdPendingAtMs = 0;

static inline uint32_t now_ms_nz()
{
    uint32_t t = (uint32_t)_millis();
    return t ? t : 1u; // 0 means "none"
}

static inline uint32_t enc_pending(bool v)
{
    uint32_t t = ((uint32_t)_millis()) & ~1u;
    if (t == 0)
        t = 2u; // never encode as "none"
    return t | (v ? 1u : 0u);
}
// Age of a pending word in ms (caller has checked w != 0). Wrap-safe.
static inline uint32_t pending_age_ms(uint32_t w)
{
    return (uint32_t)(((uint32_t)_millis()) - (w & ~1u));
}
static inline bool is_pending(uint32_t w, bool v, uint32_t windowMs)
{
    if (w == 0 || ((w & 1u) != (v ? 1u : 0u)))
        return false;
    return pending_age_ms(w) < windowMs;
}
// Claim a pending word: succeeds only if *w still equals *expected; on
// failure *expected is refreshed with the current value (CAS semantics).
static inline bool claim_word(volatile uint32_t *w, uint32_t *expected, uint32_t desired)
{
#ifdef ESP8266
    // ESP8266 Tickers run in loop context: single-threaded, plain compare+store.
    if (*w != *expected)
    {
        *expected = *w;
        return false;
    }
    *w = desired;
    return true;
#else
    return __atomic_compare_exchange_n(w, expected, desired, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
#endif
}
// Light/lock: claim the slot for `value` before sending. Returns false if a
// same-value request is still pending (age in *ageMs). On a lost race the
// loser is treated as the duplicate. Caller releases (store 0) if nothing
// was queued.
static bool claim_pending(volatile uint32_t *pword, bool value, uint32_t *ageMs)
{
    uint32_t w = __atomic_load_n(pword, __ATOMIC_ACQUIRE);
    const uint32_t desired = enc_pending(value);
    for (int attempt = 0; attempt < 2; attempt++)
    {
        if (is_pending(w, value, LIGHT_LOCK_CMD_DEBOUNCE_MS))
        {
            *ageMs = pending_age_ms(w);
            return false;
        }
        if (claim_word(pword, &w, desired))
            return true;
    }
    *ageMs = 0;
    return false;
}
// Sweep expired stamps back to 0 so a stamp that is never cleared (no door
// activity at all) cannot look fresh again after the 2^32 ms millis wrap.
// Called from update_door_state (loopTask, every status poll).
static inline void sweep_expired_pending()
{
    const uint32_t now = (uint32_t)_millis();
    uint32_t w = __atomic_load_n(&doorCmdPendingAtMs, __ATOMIC_ACQUIRE);
    if (w != 0 && (uint32_t)(now - w) >= DOOR_CMD_DEBOUNCE_MS)
        claim_word(&doorCmdPendingAtMs, &w, 0u);
    w = __atomic_load_n(&lightCmdPending, __ATOMIC_ACQUIRE);
    if (w != 0 && (uint32_t)(now - (w & ~1u)) >= LIGHT_LOCK_CMD_DEBOUNCE_MS)
        claim_word(&lightCmdPending, &w, 0u);
    w = __atomic_load_n(&lockCmdPending, __ATOMIC_ACQUIRE);
    if (w != 0 && (uint32_t)(now - (w & ~1u)) >= LIGHT_LOCK_CMD_DEBOUNCE_MS)
        claim_word(&lockCmdPending, &w, 0u);
    // stopFollowUp expires in stop_follow_up_consume(), which runs on every
    // update_door_state() call as this sweep does.
}

// ---- reverse-on-stop follow-up (upstream ac43d16, adapted) ----
// Optional (cfg_reverseOnStop, default OFF). A close request while the door is
// opening (or, Sec+2.0 only, an open request while it is closing) sends Stop.
// With the option on, the request is completed once the door reports STOPPED.
// Word: enc_pending(true = re-open, false = close), 0 = none. It is only ever
// set when the option is on and a Stop actually went out, so with the option
// off it stays 0 and stop_follow_up_consume() is a single atomic load.
// Force-close: door_command_force_close() clears the word before anything
// else, and the consumer drops it if a force-close is in flight or TTCtimer is
// armed, so a follow-up can never press into or re-arm over a force-close.
// 3000 ms: same margin as DOOR_CMD_DEBOUNCE_MS (press->report is 1.65-1.93 s
// on the Sec+1.0 home unit; upstream uses 2000).
static constexpr uint32_t STOP_FOLLOW_UP_WINDOW_MS = 3000;
static volatile uint32_t stopFollowUp = 0;
static void stop_follow_up_consume(GarageDoorCurrentState current_state);
static void force_close_retry_consume(GarageDoorCurrentState current_state);
static void open_intent_consume(GarageDoorCurrentState current_state);
#endif // not USE_GDOLIB

/******************************* SECURITY 1.0 *********************************/
#ifndef USE_GDOLIB
// time stamping
_millis_t last_tx = 0;
_millis_t msg_start = 0;
_millis_t msg_complete = 0;
bool clearToSend = false;
// wall panel management
bool wallPanelBooting = false;
bool wallPanelDetected = false;
#define WP_CONNECTED LOW
#define WP_DISCONNECTED HIGH
uint8_t wallPanelConnected;
// states
GarageDoorCurrentState doorState = (GarageDoorCurrentState)0xFF;

// power up sequence + poll items for digitial wall panel 889LM
// MJS: this is what MY 889LM exhibited when powered up (release of all buttons, and then polls)
// MJS/DK: added in additional 0x31's & 0x35's hopefully to aid older GDO to sync up
// MJS: the 0x53, GDO responds with 0x01 (we dont use response)
uint8_t secplus1States[] = {0x31, 0x31, 0x31, 0x31, 0x35, 0x35, 0x35, 0x35, 0x33, 0x33, 0x53, 0x53, 0x38, 0x3A, 0x3A, 0x3A, 0x39,
                            /* POLL ITEMS --> */ 0x38, 0x3A, 0x39, 0x3A};
#define SECPLUS1_POLL_ITEMS 4 // poll last x items at end of secplus1States[]

// values for SECURITY+1.0 communication
enum secplus1Codes : uint8_t
{
    DoorButtonPress = 0x30,
    DoorButtonRelease = 0x31,
    LightButtonPress = 0x32,
    LightButtonRelease = 0x33,
    LockButtonPress = 0x34,
    LockButtonRelease = 0x35,

    // sent by a "0x37" wall panel, and unable to actually get a status from returned byte
    QueryDoorStatus_0x37 = 0x37,

    QueryDoorStatus = 0x38,
    QueryObstructionStatus = 0x39,
    QueryLightLockStatus = 0x3A,

    // sent by a "0x37" wall panel
    QueryDoorMovingStatus = 0x40,

    // sent by wall panel at the end of its "release" button sequence
    QueryUnknownStatus_0x53 = 0x53,

    Unknown = 0xFF // (when rx fails parity test)
};

#define SEC1_CMD(s) (s == secplus1Codes::DoorButtonPress)      ? "door press"    \
                    : (s == secplus1Codes::DoorButtonRelease)  ? "door release"  \
                    : (s == secplus1Codes::LightButtonPress)   ? "light press"   \
                    : (s == secplus1Codes::LightButtonRelease) ? "light release" \
                    : (s == secplus1Codes::LockButtonPress)    ? "lock press"    \
                    : (s == secplus1Codes::LockButtonRelease)  ? "lock release"  \
                                                               : "unknown"

// prototypes
bool process_PacketAction(PacketAction &pkt_ac);
bool door_command(DoorAction action); // false = dropped (debounce) or not queued
bool transmitSec1(byte toSend);
bool transmitSec2(PacketAction &pkt_ac);
void obstruction_timer();
void sec1_poll_status(uint8_t sec1PollCmd);
#ifdef ESP32
void receiveErrorHandler(hardwareSerial_error_t error);
#endif
#endif // not USE_GDOLIB

void manual_recovery();

#ifdef USE_GDOLIB
/****************************************************************************
 * Callback for GDOLIB status
 */
static void gdo_event_handler(const gdo_status_t *status, gdo_cb_event_t event, void *arg)
{
    switch (event)
    {
    case GDO_CB_EVENT_SYNCED:
        ESP_LOGI(TAG, "GDO event: synced: %s, protocol: %s", status->synced ? "true" : "false", gdo_protocol_type_to_string(status->protocol));
        if (status->protocol == GDO_PROTOCOL_SEC_PLUS_V2)
        {
            ESP_LOGI(TAG, "Client ID: %" PRIu32 ", Rolling code: %" PRIu32, status->client_id, status->rolling_code);
        }

        if (!status->synced)
        {
            if (gdo_set_rolling_code(status->rolling_code + 100) != ESP_OK)
            {
                ESP_LOGE(TAG, "Failed to set rolling code");
            }
            else
            {
                ESP_LOGI(TAG, "Rolling code set to %" PRIu32 ", retrying sync", status->rolling_code);
                gdo_sync();
            }
        }
        break;
    case GDO_CB_EVENT_LIGHT:
        ESP_LOGI(TAG, "GDO event: light: %s (%s)", gdo_light_state_to_string(status->light), timeString());
        notify_homekit_light(status->light == gdo_light_state_t::GDO_LIGHT_STATE_ON);
        break;
    case GDO_CB_EVENT_LOCK:
        ESP_LOGI(TAG, "GDO event: lock remotes: %s (%s)", gdo_lock_state_to_string(status->lock), timeString());
        notify_homekit_target_lock(gdo_to_homekit_lock_target_state[status->lock]);
        notify_homekit_current_lock(gdo_to_homekit_lock_current_state[status->lock]);
        break;
    case GDO_CB_EVENT_DOOR_POSITION:
    {
        ESP_LOGI(TAG, "GDO event: door: %s, %3d, target: %3d", gdo_door_state_to_string(status->door),
                 status->door_position / 100, (status->door_target >= 0) ? status->door_target / 100 : -1);
        garage_door.active = true;
        if ((garage_door.current_state != gdo_to_homekit_door_current_state[status->door]) && (status->door != GDO_DOOR_STATE_UNKNOWN))
        {
            notify_homekit_current_door_state_change(gdo_to_homekit_door_current_state[status->door]);
            notify_homekit_target_door_state_change(gdo_to_homekit_door_target_state[status->door]);

            // If we are using Sec+2.0 built-in time-to-close then reset the TTC to zero when door is closed
            if (status->door == GDO_DOOR_STATE_CLOSED && doorControlType == 2 && userConfig->getBuiltInTTC())
                gdo_set_time_to_close(0);
        }
        break;
    }
    case GDO_CB_EVENT_LEARN:
        ESP_LOGI(TAG, "GDO event: learn: %s", gdo_learn_state_to_string(status->learn));
        break;
    case GDO_CB_EVENT_OBSTRUCTION:
        ESP_LOGI(TAG, "GDO event: obstruction: %s (%s)", gdo_obstruction_state_to_string(status->obstruction), timeString());
        notify_homekit_obstruction(status->obstruction == gdo_obstruction_state_t::GDO_OBSTRUCTION_STATE_OBSTRUCTED);
        if (motionTriggers.bit.obstruction && garage_door.obstructed)
        {
            notify_homekit_motion(true);
        }
        break;
    case GDO_CB_EVENT_MOTION:
        ESP_LOGI(TAG, "GDO event: motion: %s", gdo_motion_state_to_string(status->motion));
        // We got a motion message, so we know we have a motion sensor
        // If it's not yet enabled, add the service
        if (!garage_door.has_motion_sensor)
        {
            ESP_LOGI(TAG, "Detected new Motion Sensor. Enabling Service");
            motionTriggers.bit.motion = 1;
            userConfig->set(cfg_motionTriggers, motionTriggers.asInt);
            enable_service_homekit_motion(false); // ESP32 with HomeSpan can do this without reboot
        }
        notify_homekit_motion(status->motion == gdo_motion_state_t::GDO_MOTION_STATE_DETECTED);
        break;
    case GDO_CB_EVENT_BATTERY:
        ESP_LOGI(TAG, "GDO event: battery: %s", gdo_battery_state_to_string(status->battery));
        garage_door.batteryState = status->battery;
        break;
    case GDO_CB_EVENT_BUTTON:
        ESP_LOGI(TAG, "GDO event: button: %s", gdo_button_state_to_string(status->button));
        if (status->button == GDO_BUTTON_STATE_PRESSED)
            manual_recovery();
        break;
    case GDO_CB_EVENT_MOTOR:
        ESP_LOGI(TAG, "GDO event: motor: %s", gdo_motor_state_to_string(status->motor));
        break;
    case GDO_CB_EVENT_OPENINGS:
        ESP_LOGI(TAG, "GDO event: openings: %d", status->openings);
        garage_door.openingsCount = status->openings;
        break;
    case GDO_CB_EVENT_SET_TTC:
        ESP_LOGI(TAG, "GDO event: set TTC: %d", status->ttc_seconds);
        break;
    case GDO_CB_EVENT_UPDATE_TTC:
        ESP_LOGI(TAG, "GDO event: update TTC: %d", status->ttc_seconds);
        break;
    case GDO_CB_EVENT_CANCEL_TTC:
        ESP_LOGI(TAG, "GDO event: cancel TTC");
        if (doorControlType == 2 && userConfig->getBuiltInTTC())
            gdo_set_time_to_close(0);
        break;
    case GDO_CB_EVENT_PAIRED_DEVICES:
        ESP_LOGI(TAG, "GDO event: paired devices, %d remotes, %d keypads, %d wall controls, %d accessories, %d total",
                 status->paired_devices.total_remotes, status->paired_devices.total_keypads,
                 status->paired_devices.total_wall_controls, status->paired_devices.total_accessories,
                 status->paired_devices.total_all);
        break;
    case GDO_CB_EVENT_OPEN_DURATION_MEASUREMENT:
        garage_door.openDuration = (status->open_ms + 500) / 1000; // round up/down to closest second
        ESP_LOGI(TAG, "GDO event: open duration: %d seconds (%s)", garage_door.openDuration, timeString());
        break;
    case GDO_CB_EVENT_CLOSE_DURATION_MEASUREMENT:
        garage_door.closeDuration = (status->close_ms + 500) / 1000; // round up/down to closest second
        ESP_LOGI(TAG, "GDO event: close duration: %d seconds (%s)", garage_door.closeDuration, timeString());
        break;
    default:
        ESP_LOGI(TAG, "GDO event: unknown: %d", event);
        break;
    }

    // Save rolling code if we have exceeded max limit.
    gdo_status.rolling_code = status->rolling_code;
    // ESP_LOGI(TAG, "Rolling code: %lu", gdo_status.rolling_code);
    if (gdo_status.rolling_code >= (last_saved_code + MAX_CODES_WITHOUT_FLASH_WRITE))
    {
        save_rolling_code();
    }
}
#endif

/****************************************************************************
 * Initialize communications with garage door.
 */

void initialize_gdo_codes(uint32_t id)
{
    if (doorControlType != 2)
        return;

    if (id)
    {
        // We have an ID code, retrieve last saved rolling code which may be behind what the GDO thinks.
        // Increment rolling code so that it will be ahead of what the GDO thinks it should be.
        rolling_code = read_door_int(nvram_rolling) + MAX_CODES_WITHOUT_FLASH_WRITE;
        id_code = id;
    }
    else
    {
        ESP_LOGI(TAG, "Generate a new random ID code for Sec+2.0");
        id_code = (random(0x1, 0xFFF) << 12) | SECPLUS2_DEVICE_CLASS_ID;
        write_door_int(nvram_id_code, id_code);
        rolling_code = 0;
    }
    ESP_LOGI(TAG, "Our ID code %lu (0x%02lX)", id_code, id_code);
    ESP_LOGI(TAG, "Our rolling code %lu (0x%02X)", rolling_code, rolling_code);
    save_rolling_code();

    // Series of get openings and status syncs the GDO with our rolling code.
    send_get_openings();
    send_get_status();
    send_get_openings();
    send_get_status();
}

void setup_comms()
{
    if (comms_setup_done)
        return;

    if (doorControlType == 0)
        doorControlType = userConfig->getGDOSecurityType();

#if defined(ESP8266) || !defined(USE_GDOLIB)
    IRAM_START(TAG);
    // IRAM heap is used only for allocating globals, to leave as much regular heap
    // available during operations.  We need to carefully monitor useage so as not
    // to exceed available IRAM.  We can adjust the LOG_BUFFER_SIZE (in log.h) if we
    // need to make more space available for initialization.
    txQueueCreate();

    // set to output (not currently used (prob not ported over) using now for new disconnect of wall panel)
    pinMode(STATUS_DOOR_PIN, OUTPUT);

    if (doorControlType == 1)
    {
        ESP_LOGI(TAG, "=== Setting up comms for SECURITY+1.0 protocol");

        // ESP32:GPIO_NUM_26 - ESP8266:GPIO_NUM16(D0)
        // ⁡⁢⁣⁢NC RELAY (AQY412)⁡
        // enable wall panel
        wallPanelConnected = WP_CONNECTED;
        digitalWrite(STATUS_DOOR_PIN, wallPanelConnected);

        // set minimum delay between tx bytes
        tx_minimum_delay = SECPLUS1_TX_MINIMUM_DELAY;

#ifdef ESP32
        gpio_reset_pin(UART_TX_PIN);
        gpio_reset_pin(UART_RX_PIN);
        Sec1Serial.begin(1200, SERIAL_8E1, UART_RX_PIN, UART_TX_PIN, true);
        // Make sure the RX pin is pulled up and not pulled down, otherwise we will get a lot of receive errors.
        // (upstream a585a54, ratgdo#192)
        gpio_pulldown_dis(UART_RX_PIN);
        gpio_pullup_en(UART_RX_PIN);
        Sec1Serial.onReceiveError(receiveErrorHandler);
        // Echo read in transmitSec1() (upstream 83ac8c8): one 8E1 byte at 1200 baud takes
        // 9.17 ms on the wire before its echo can arrive, so the old 10 ms readBytes()
        // usually missed it and the echo was later parsed by comms_loop_sec1() as an
        // incoming wall-panel byte (manual_recovery() push count + door-key motion for
        // our own press). Hand bytes over one at a time and wait up to 20 ms.
        // setRxFIFOFull(1) is already the core default at <= 57600 baud with no
        // onReceive callback (core 3.3.11); set explicitly so a core change can't undo it.
        Sec1Serial.setRxFIFOFull(1);
        Sec1Serial.setTimeout(20); // 20 ms used for Sec1Serial.readBytes() in transmitSec1()
#else
        Sec1Serial.begin(1200, SWSERIAL_8E1, UART_RX_PIN, UART_TX_PIN, true, 32);
        Sec1Serial.onReceive(receiveHandler);
#endif

        wallPanelDetected = false;
        wallPanelBooting = false;
        doorState = (GarageDoorCurrentState)0xFF;
    }
    else if (doorControlType == 2)
    {
        ESP_LOGI(TAG, "=== Setting up comms for SECURITY+2.0 protocol");

        sw_serial.begin(9600, SWSERIAL_8N1, UART_RX_PIN, UART_TX_PIN, true, 32);
        sw_serial.enableIntTx(false);
        sw_serial.enableAutoBaud(true); // found in ratgdo/espsoftwareserial branch autobaud

        // read from flash, default of 0 if file not exist
        initialize_gdo_codes(read_door_int(nvram_id_code));
    }
    else
    {
        ESP_LOGI(TAG, "=== Setting up comms for dry contact protocol");
        pinMode(UART_TX_PIN, OUTPUT);
    }
    force_recover.push_count = 0;
    force_recover.enable = true;
    IRAM_END(TAG);
#else // !USE_GDOLIB
    esp_err_t err = ESP_OK;

    if ((doorControlType == 1) || (doorControlType == 2))
    {
        gdo_config_t gdo_conf = {
            .uart_num = UART_NUM_1,
            .obst_from_status = userConfig->getObstFromStatus(),
            .invert_uart = true,
            .uart_tx_pin = UART_TX_PIN,
            .uart_rx_pin = UART_RX_PIN,
            .obst_in_pin = INPUT_OBST_PIN,
            .obst_tp_pin = GPIO_NUM_0,  // only used for testing obstruction sensor
            .dc_open_pin = GPIO_NUM_0,  // disable dry-contact
            .dc_close_pin = GPIO_NUM_0, // disable dry-contact
            .dc_discrete_open_pin = GPIO_NUM_0,
            .dc_discrete_close_pin = GPIO_NUM_0,
            .use_sw_serial = userConfig->getUseSWserial(),
        };
        if (userConfig->getDCOpenClose())
        {
            // Enable dry-contact (to trigger door open/close)
            gdo_conf.dc_open_pin = DRY_CONTACT_OPEN_PIN;
            gdo_conf.dc_close_pin = DRY_CONTACT_CLOSE_PIN;
        }
        if ((err = gdo_init(&gdo_conf)) != ESP_OK)
        {
            ESP_LOGE(TAG, "gdo_init failed with error: %d", err);
            return;
        }
        // read from flash, default of 0 if file not exist
        uint32_t id_code = read_door_int(nvram_id_code);
        uint32_t rolling_code = read_door_int(nvram_rolling);
        if (!id_code || !rolling_code)
        {
            ESP_LOGI(TAG, "generate new id code");
            id_code = (random(0x1, 0xFFF) << 12) | SECPLUS2_DEVICE_CLASS_ID;
            write_door_int(nvram_id_code, id_code);
        }
        ESP_LOGI(TAG, "id code %lu (0x%02lX)", id_code, id_code);

        // last saved rolling code may be behind what the GDO thinks, so bump it up so that it will
        // always be ahead of what the GDO thinks it should be, and save it.
        rolling_code = (rolling_code != 0) ? rolling_code + MAX_CODES_WITHOUT_FLASH_WRITE : 0;
        ESP_LOGI(TAG, "rolling code %lu (0x%02X)", rolling_code, rolling_code);
        if (doorControlType == 2)
        {
            if ((err = gdo_set_protocol(GDO_PROTOCOL_SEC_PLUS_V2)) != ESP_OK)
            {
                ESP_LOGE(TAG, "gdo_set_protocol failed with error: %d", err);
                return;
            }
            gdo_set_client_id(id_code);
            gdo_set_rolling_code(rolling_code);
            save_rolling_code();
        }
        else
        {
            if ((err = gdo_set_protocol(GDO_PROTOCOL_SEC_PLUS_V1)) != ESP_OK)
            {
                ESP_LOGE(TAG, "gdo_set_protocol failed with error: %d", err);
                return;
            }
        }
        if ((err = gdo_start(gdo_event_handler, NULL)) != ESP_OK)
        {
            ESP_LOGE(TAG, "gdo_start failed with error: %d", err);
            return;
        }
        gdo_get_status(&gdo_status);
    }
    else
    {
        // door control is dry contact
        gdo_config_t gdo_conf = {
            .uart_num = UART_NUM_1, // not used for dry contact
            .obst_from_status = false,
            .invert_uart = true, // not used for dry contact
            .uart_tx_pin = UART_TX_PIN,
            .uart_rx_pin = UART_RX_PIN, // not used for dry contact
            .obst_in_pin = INPUT_OBST_PIN,
            .obst_tp_pin = GPIO_NUM_0, // only used for testing obstruction sensor
            .dc_open_pin = DRY_CONTACT_OPEN_PIN,
            .dc_close_pin = DRY_CONTACT_CLOSE_PIN,
            .dc_discrete_open_pin = DISCRETE_OPEN_PIN,
            .dc_discrete_close_pin = DISCRETE_CLOSE_PIN,
            .dc_debounce_ms = (uint32_t)userConfig->getDCDebounceDuration(),
        };
        if ((err = gdo_set_protocol(GDO_PROTOCOL_DRY_CONTACT)) != ESP_OK)
        {
            ESP_LOGE(TAG, "gdo_set_protocol failed with error: %d", err);
            return;
        }
        // gdo_set_obst_test_pulse_timer(10000, true); // only used for testing obstruction sensor
        if ((err = gdo_init(&gdo_conf)) != ESP_OK)
        {
            ESP_LOGE(TAG, "gdo_init failed with error: %d", err);
            return;
        }
        if ((err = gdo_start(gdo_event_handler, NULL)) != ESP_OK)
        {
            ESP_LOGE(TAG, "gdo_start failed with error: %d", err);
            return;
        }
        gdo_get_status(&gdo_status);
    }
    force_recover.push_count = 0;
    force_recover.enable = true;
#endif

#ifndef USE_GDOLIB
    if (!(get_obstruction_from_status = userConfig->getObstFromStatus()))
    {
        // pin-based obstruction detection attempted only if user not requested to get from status
        ESP_LOGI(TAG, "Initialize for pin-based obstruction detection");
#if defined(ESP8266) || defined(OBST_PIN_NORMAL)
        pinMode(INPUT_OBST_PIN, INPUT);
#else
        // enable pull up for pin inversion on RATDGO32/RATDGO32 DISCO (ESP32)
        pinMode(INPUT_OBST_PIN, INPUT_PULLUP);
#endif
        // FALLING from https://github.com/ratgdo/esphome-ratgdo/blob/e248c705c5342e99201de272cb3e6dc0607a0f84/components/ratgdo/ratgdo.cpp#L54C14-L54C14
        attachInterrupt(INPUT_OBST_PIN, isr_obstruction, FALLING);
    }
    else
    {
        ESP_LOGI(TAG, "Use status messages for obstruction detection");
    }
    // set the status pin for output
    pinMode(STATUS_OBST_PIN, OUTPUT);
#endif

    // Restore previously saved door open/close duration history
    read_door_data(nvram_open_history, &openHistory, sizeof(openHistory));
    read_door_data(nvram_close_history, &closeHistory, sizeof(closeHistory));
    if (openHistory.max != DOOR_MAX_HISTORY || closeHistory.max != DOOR_MAX_HISTORY)
    {
        // Someone changed the DOOR_MAX_HISTORY const. Reset everything
        ESP_LOGI(TAG, "New DOOR_MAX_HISTORY (new %d was %d) for door open/close durations, reset door history to zero", DOOR_MAX_HISTORY, openHistory.max);
        openHistory = {}; // reset to defaults
        closeHistory = {};
        write_door_data(nvram_open_history, &openHistory, sizeof(openHistory));
        write_door_data(nvram_close_history, &closeHistory, sizeof(closeHistory));
    }
    else
    {
        garage_door.openDuration = (doorMedian(openHistory.duration, std::min(openHistory.count, DOOR_MAX_HISTORY)) + 500) / 1000;    // round up/down to closest second
        garage_door.closeDuration = (doorMedian(closeHistory.duration, std::min(closeHistory.count, DOOR_MAX_HISTORY)) + 500) / 1000; // round up/down to closest second
    }
    ESP_LOGI(TAG, "Door open history (%d):  %lums, %lums, %lums, %lums, %lums, %lums; Median: %dsecs", openHistory.count,
             openHistory(1), openHistory(2), openHistory(3), openHistory(4), openHistory(5), openHistory(6), garage_door.openDuration);
    ESP_LOGI(TAG, "Door close history (%d): %lums, %lums, %lums, %lums, %lums, %lums; Median: %dsecs", closeHistory.count,
             closeHistory(1), closeHistory(2), closeHistory(3), closeHistory(4), closeHistory(5), closeHistory(6), garage_door.closeDuration);

    // v31: seed the Ticker-safe auto-close config cache before the
    // first tick fires. After this, checkAutoClose reads from the
    // cache instead of taking userConfig (audit #8 race).
    comms_refresh_auto_close_config();
    // HK-FC: seed the press-mechanic + hold-ms caches at boot so the
    // first force-close after reboot uses the saved config rather than
    // the static initializer value. Pre-this-commit a user-set
    // forceCloseHoldMs would only take effect after the first settings
    // save post-reboot — surprising. Now boot-load matches.
    comms_refresh_force_close_hold_ms();
    comms_refresh_force_close_single_hold();

    // v22: window-aware scheduler instead of unconditional 60s tick.
    // When autoClose is OFF, no ticker is attached. When ON with
    // ignoreWindow=true, a recurring 60s tick runs. When ON with a time
    // window, a one-shot timer sleeps until the window opens, then a
    // 60s tick runs through the window, then we re-arm the one-shot.
    update_auto_close_schedule();

    comms_setup_done = true;
}

/****************************************************************************
 * shutdown communications
 */
void shutdown_comms()
{
    if (!comms_setup_done)
        return;

    comms_setup_done = false;
#ifdef USE_GDOLIB
    // Shutdown GDO comms
    gdo_deinit();
#else
    if (doorControlType == 1)
    {
        Sec1Serial.end();
    }
    else
    {
        sw_serial.end();
    }
#ifdef ESP32
    // gpio_reset_pin() leaves the pin as an input with its pull-up enabled. The bus
    // is inverted (pin HIGH asserts it), so hold TX low instead (upstream 32bb101).
    gpio_reset_pin(UART_TX_PIN);
    gpio_pullup_dis(UART_TX_PIN);
    gpio_pulldown_en(UART_TX_PIN);
    gpio_reset_pin(UART_RX_PIN);
#endif
#endif
}

/****************************************************************************
 * Helper functions for GDO communications.
 */
void save_rolling_code()
{
    if (doorControlType != 2)
        return;

#ifdef USE_GDOLIB
    if (gdo_status.rolling_code != 0)
        gdo_get_status(&gdo_status); // get most recent rolling code if we are not resetting it.
    ESP_LOGI(TAG, "Save rolling code: %d", gdo_status.rolling_code);
    write_door_int(nvram_rolling, gdo_status.rolling_code);
    last_saved_code = gdo_status.rolling_code;
#else  // !USE_GDOLIB
    write_door_int(nvram_rolling, rolling_code);
    last_saved_code = rolling_code;
#endif // !USE_GDOLIB
}

void reset_door()
{
#ifdef USE_GDOLIB
    gdo_status.rolling_code = 0; // because sync_and_reboot writes this.
#else
    rolling_code = 0; // because sync_and_reboot writes this.
#endif
    erase_door_data(nvram_rolling);
    erase_door_data(nvram_id_code);
    erase_door_data(nvram_has_motion);
    erase_door_data(nvram_open_history);
    erase_door_data(nvram_close_history);
}
#ifndef USE_GDOLIB
/****************************************************************************
 * Sec+ 1.0 loop functions.
 */
void sec1_poll_status(uint8_t sec1PollCmd)
{
    // send through queue
    PacketData data;
    data.type = PacketDataType::Status;
    data.value.cmd = sec1PollCmd;
    Packet pkt = Packet(PacketCommand::Status, data, id_code);
    PacketAction pkt_ac = {pkt, true, 0};

    if (!txQueuePush(&pkt_ac))
    {
        ESP_LOGE(TAG, "packet queue full, dropping panel emulation status pkt");
    }
}

void wallPlate_Emulation()
{
    if (wallPanelDetected)
        return;

    _millis_t currentMillis = _millis();
    static _millis_t lastRequestMillis = 0;
    static _millis_t startMillis = currentMillis;
    static bool emulateWallPanel = false;
    static uint32_t delay = SECPLUS1_TX_MINIMUM_DELAY;

    // transmit every x ms
    if (emulateWallPanel && (uint32_t)(currentMillis - lastRequestMillis) > delay)
    {
        static uint32_t stateIndex = 0;

        lastRequestMillis = currentMillis;
        sec1_poll_status(secplus1States[stateIndex]);
        // set next poll
        stateIndex++;

        // at the 1st poll item? switch rate of send
        if (delay < SECPLUS1_EMULATION_POLL_RATE && secplus1States[stateIndex] == secplus1Codes::QueryDoorStatus)
        {
            // switch to poll rate of 250ms
            delay = SECPLUS1_EMULATION_POLL_RATE;
        }

        // at the end?
        if (stateIndex == sizeof(secplus1States))
        {
            // loop back for polls
            stateIndex = sizeof(secplus1States) - SECPLUS1_POLL_ITEMS;

            // Check that the garage door is responding to our emulation after 5 seconds.
            // If not then we will redo the initialization sequence.
            static bool success = false;
            static _millis_t lastCheck = currentMillis;
            if (!success && (currentMillis - lastCheck) > SECPLUS1_EMULATION_COMMS_TIMEOUT)
            {
                lastCheck = currentMillis;
                if (garage_door.current_state == (GarageDoorCurrentState)0xFF)
                {
                    ESP_LOGW(TAG, "Wall panel emulation failed, no response from garage door");
                    // Try again, this time start from the first lock button release (0x35)
                    stateIndex = 0;
                    while (stateIndex < sizeof(secplus1States) && secplus1States[stateIndex] != secplus1Codes::LockButtonRelease)
                        stateIndex++;
                    if (stateIndex >= sizeof(secplus1States)) // safety
                        stateIndex = 0;
                    // How about we try a little slower this time, just in case.
                    delay = SECPLUS1_TX_MINIMUM_DELAY * 2;
                }
                else
                {
                    ESP_LOGI(TAG, "Wall panel emulation successful, garage door responding");
                    success = true;
                }
            }
        }
        return;
    }

    // Only get this far if we have not detected a digital wall panel or started emulation
    // wait up to 15 seconds to look for an existing wallplate or it could be booting, so need to wait
    if (currentMillis - startMillis < SECPLUS1_DIGITAL_WALLPLATE_TIMEOUT || wallPanelBooting == true)
    {
        if (currentMillis - lastRequestMillis > 1000)
        {
            ESP_LOGI(TAG, "Looking for security+ 1.0 DIGITAL wall panel...");
            lastRequestMillis = currentMillis;
        }

        if (!wallPanelDetected && (garage_door.current_state != (GarageDoorCurrentState)0xFF || garage_door.current_lock != (LockCurrentState)0xFF))
        {
            wallPanelDetected = true;
            wallPanelBooting = false;
            ESP_LOGI(TAG, "DIGITAL Wall panel detected.");
            return;
        }
    }
    else
    {
        if (!emulateWallPanel && !wallPanelDetected)
        {
            emulateWallPanel = true;
            garage_door.wallPanelEmulated = true;
            ESP_LOGI(TAG, "No DIGITAL wall panel detected. Switching to emulation mode.");
        }
    }
}

// Forward decl — defined alongside the force-close state machine below.
// Clears in-flight force-close flags (forceCloseInProgress, forceCloseAttempt,
// forceCloseGapTimer). Safe to call when no force-close is in flight (no-op).
static void clear_force_close_state(const char *reason);

void update_door_state(GarageDoorCurrentState current_state)
{
    static _millis_t start_opening = 0;
    static _millis_t start_closing = 0;
    _millis_t now = _millis();
    sweep_expired_pending();

    GarageDoorTargetState target_state = garage_door.target_state;

    // Determine target state
    switch (current_state)
    {
    case GarageDoorCurrentState::CURR_OPEN:
        target_state = GarageDoorTargetState::TGT_OPEN;
        break;
    case GarageDoorCurrentState::CURR_CLOSED:
        target_state = GarageDoorTargetState::TGT_CLOSED;
        break;
    case GarageDoorCurrentState::CURR_OPENING:
        target_state = GarageDoorTargetState::TGT_OPEN;
        break;
    case GarageDoorCurrentState::CURR_CLOSING:
        target_state = GarageDoorTargetState::TGT_CLOSED;
        break;
    case GarageDoorCurrentState::CURR_STOPPED:
        target_state = (garage_door.current_state == GarageDoorCurrentState::CURR_CLOSING)
                           ? GarageDoorTargetState::TGT_CLOSED
                           : GarageDoorTargetState::TGT_OPEN;
        break;
    default:
        ESP_LOGE(TAG, "Update to unknown door state: %d", current_state);
        break;
    } // end switch

    // Terminate any timers started to check for success
    switch (current_state)
    {
    case GarageDoorCurrentState::CURR_CLOSING:
        // v40 (audit W14): two-phase cleanup on CURR_CLOSING. Pre-v40 the
        // TTCtimer.active() gate ALSO controlled clear_force_close_state,
        // which left the gap window between press 1 release and press 2
        // unprotected — during the gap, forceCloseGapTimer is the active
        // one (TTCtimer is detached), so the gate failed → state didn't
        // clear → gap timer fired press 2 onto an already-closing door
        // → Sec+1.0 toggled it back open. Worse, forceCloseInProgress
        // also leaked.
        //
        // Phase 1: TTCtimer detach — STILL gated on TTCtimer.active()
        // because the detach is only meaningful when a timer is live
        // (it's logged for diagnostics). The "force me to resend state"
        // line also stays inside this gate since it's tied to the TTC
        // delay's prior state suppression.
        //
        // Phase 2: clear_force_close_state — UNCONDITIONAL on every
        // CURR_CLOSING transition. The function early-returns via
        // ACQUIRE-load on `forceCloseInProgress` if no force-close is
        // in flight, so the cost is one atomic load. This catches the
        // gap-window case AND the press-1-hold case AND any future
        // stage that doesn't yet exist. Drops a redundant press 2 onto
        // a closing door and unwinds the leak in one place.
        if (TTCtimer.active())
        {
            ESP_LOGI(TAG, "Door closing, canceling TTC delay timer");
            // detach TTCtimer: door reached CURR_CLOSING — TTC delay or
            // force-close press 1 hold no longer needed. Force-close flag
            // unwind is covered by W14 unconditional clear_force_close_state()
            // call at the next statement (line ~1103).
            TTCtimer.detach();
#ifndef USE_GDOLIB
            // The delay flashes the light with light-button presses and only
            // sends their release when it runs to its end. Cancelled here, the
            // light button was left pressed, and the opener then ignores the
            // door button: an Open during a force-close did nothing, 0 of 10
            // times. Measured on the door 2026-12-11: with a light release
            // sent first, the same Open reversed the door 3 of 3 times.
            if (doorControlType == 1)
                sec1_light_release(2);
#endif
            // This will force us to send current state to browser, so it reports correct state.
            last_reported_garage_door.current_state = (GarageDoorCurrentState)0xFF;
        }
        // v40 (W14): unconditional unwind covers gap-timer window too.
        clear_force_close_state("door=Closing detected (TTC, force-close press hold, OR gap window)");
        // If we were in a automatic close timeout, cancel and reset that.
        cancel_builtin_TTC_countdown();
        // Fall through to "opening"
    case GarageDoorCurrentState::CURR_OPENING:
        // Terminate the timer that confirms that a door open/close actually worked.
        // detach checkDoorMoving: door reached commanded state (Opening/Closing) —
        // moving-watchdog no longer needed. Distinct from TTCtimer.
        checkDoorMoving.detach();
        break;

    case GarageDoorCurrentState::CURR_OPEN:
    case GarageDoorCurrentState::CURR_CLOSED:
    case GarageDoorCurrentState::CURR_STOPPED:
        // NOTE: removed defensive clear_force_close_state() here in
        // v3.4.4-forceclose.17. update_door_state() is invoked on EVERY
        // status poll, not only on state transitions, so calling
        // clear_force_close_state from the CURR_OPEN case fired during
        // an in-flight force-close (door still physically Open while
        // attempt 1's hold timer was running) — wiping forceCloseAttempt
        // mid-sequence. The release callback then sent "attempt 0
        // release" and the firmware looped a second 2-attempt sequence
        // on top of the first. The CURR_CLOSING fix above is the actual
        // leak-stopper; this branch was over-defensive.
        // If timer that checks door completely opens/closes is active, cancel it.
        if (checkDoorCompleted.active())
        {
            // detach checkDoorCompleted: door reached terminal state
            // (OPEN/CLOSED/STOPPED) — completion-watchdog no longer needed.
            // Distinct from TTCtimer.
            checkDoorCompleted.detach();
        }
        break;
    default:
        // We logged an error in the previous switch()
        break;
    } // end switch

    // Calculate door open/close duration
    if (current_state == CURR_OPENING && garage_door.current_state == CURR_CLOSED)
    {
        start_opening = now;
        ESP_LOGD(TAG, "Record start time of door opening: %llums", (uint64_t)start_opening);
    }
    else if (current_state == CURR_OPEN && garage_door.current_state == CURR_OPENING && start_opening > 0)
    {
        uint32_t duration = (uint32_t)(now - start_opening);
        if (DOOR_MIN_DURATION <= duration && duration <= DOOR_MAX_DURATION)
        {
            openHistory.duration[openHistory.count++ % DOOR_MAX_HISTORY] = duration;
            uint32_t median = doorMedian(openHistory.duration, std::min(openHistory.count, DOOR_MAX_HISTORY));
            garage_door.openDuration = (median + 500) / 1000; // round up/down to closest second
            ESP_LOGI(TAG, "Door open duration: %lums, History: %lums, %lums, %lums, %lums, %lums; Median: %lums (%s)",
                     duration, openHistory(2), openHistory(3), openHistory(4), openHistory(5), openHistory(6),
                     median, timeString());
            write_door_data(nvram_open_history, &openHistory, sizeof(openHistory));
        }
        else
        {
            start_opening = 0;
            ESP_LOGW(TAG, "Ignoring implausibly short or long open duration: %lums (%s)", (uint32_t)duration, timeString());
        }
    }
    else if (current_state == CURR_CLOSING && garage_door.current_state == CURR_OPEN)
    {
        start_closing = now;
        ESP_LOGD(TAG, "Record start time of door closing: %llums", (uint64_t)start_closing);
    }
    else if (current_state == CURR_CLOSED && garage_door.current_state == CURR_CLOSING && start_closing > 0)
    {
        uint32_t duration = (uint32_t)(now - start_closing);
        if (DOOR_MIN_DURATION <= duration && duration <= DOOR_MAX_DURATION)
        {
            closeHistory.duration[closeHistory.count++ % DOOR_MAX_HISTORY] = duration;
            uint32_t median = doorMedian(closeHistory.duration, std::min(closeHistory.count, DOOR_MAX_HISTORY));
            garage_door.closeDuration = (median + 500) / 1000; // round up/down to closest second
            ESP_LOGI(TAG, "Door close duration: %lums, History: %lums, %lums, %lums, %lums, %lums; Median: %lums (%s)",
                     duration, closeHistory(2), closeHistory(3), closeHistory(4), closeHistory(5), closeHistory(6),
                     median, timeString());
            write_door_data(nvram_close_history, &closeHistory, sizeof(closeHistory));
        }
        else
        {
            start_closing = 0;
            ESP_LOGW(TAG, "Ignoring implausibly short or long close duration: %lums (%s)", (uint32_t)duration, timeString());
        }
    }
    else if ((current_state == CURR_STOPPED && (start_opening > 0 || start_closing > 0)) ||
             (current_state == CURR_OPENING && garage_door.current_state == CURR_CLOSING) ||
             (current_state == CURR_CLOSING && garage_door.current_state == CURR_OPENING))
    {
        // If door is stopped (neither fully open or fully closed) then abort measuring duration
        start_opening = 0;
        start_closing = 0;
        ESP_LOGD(TAG, "Aborting door open/close duration calculation");
    }

    // retrieve number of door open/close cycles.
    if (!garage_door.active || (current_state == CURR_CLOSED && (current_state != garage_door.current_state)))
    {
        garage_door.active = true;
        send_get_openings();
    }

    // Inform HomeKit if there is a change in door state.
    if ((target_state != garage_door.target_state) ||
        (current_state != garage_door.current_state))
    {
        ESP_LOGI(TAG, "Door state changing from %s to %s (target %s)", DOOR_STATE(garage_door.current_state), DOOR_STATE(current_state), DOOR_STATE(target_state));
        // Snapshot the OLD current_state BEFORE notify_homekit_current_door_state_change
        // overwrites garage_door.current_state (homekit.cpp: it assigns the new
        // state on its first line). The auto-close hook below needs the prior
        // state to detect a genuine transition INTO Open; reading the global
        // after the notify always sees the new value, so the `!= CURR_OPEN`
        // edge test silently never fired and doorOpenedAtMillis was only ever
        // anchored by checkAutoClose's bootstrap (countdown started at the first
        // tick, not the physical open — log-audit door auto-close countdown bug).
        GarageDoorCurrentState prev_current_state = garage_door.current_state;
        // Door command debounce: the door visibly reacted, allow the next command.
        // Deliberately NOT at the top of this function (where upstream clears):
        // Sec+1.0 calls update_door_state on every ~1 s poll, which would shrink
        // the window below the measured press->transition time. Target-only
        // changes do not clear it.
        if (current_state != prev_current_state)
        {
            __atomic_store_n(&doorCmdPendingAtMs, 0u, __ATOMIC_RELEASE);
            // Remember how the door came to be stopped. Only a door stopped on
            // its way up may be closed by the Home tile's next tap; one that
            // stopped on its way down may have stopped on something.
            if (current_state == GarageDoorCurrentState::CURR_STOPPED)
                doorStoppedWhileOpening = (prev_current_state == GarageDoorCurrentState::CURR_OPENING);
            else
                doorStoppedWhileOpening = false;
        }
        notify_homekit_current_door_state_change(current_state);
        notify_homekit_target_door_state_change(target_state);

        // Auto-close hook — record when door becomes Open (uptime millis,
        // works without NTP), clear on any other state. Edge test uses the
        // pre-notify snapshot so a real CLOSED/OPENING→OPEN transition anchors
        // the countdown to the physical open.
        if (current_state == GarageDoorCurrentState::CURR_OPEN &&
            prev_current_state != GarageDoorCurrentState::CURR_OPEN)
        {
            doorOpenedAtMillis = millis();
            autoCloseFiredThisCycle = false;
            ESP_LOGD(TAG, "AUTO-CLOSE: door opened at uptime %u ms — countdown starts", doorOpenedAtMillis);
        }
        else if (current_state != GarageDoorCurrentState::CURR_OPEN && doorOpenedAtMillis != 0)
        {
            doorOpenedAtMillis = 0;
            autoCloseFiredThisCycle = false;
        }
    }

    // Update the global
    doorState = current_state;

#ifndef USE_GDOLIB
    // Last, so a follow-up command sees the state just reported above and the
    // door-command debounce has already been released by the state change.
    stop_follow_up_consume(current_state);
    force_close_retry_consume(current_state);
    open_intent_consume(current_state);
#endif
}

// Echo of our own button byte that missed the read in transmitSec1().
// loopTask only (transmitSec1 and comms_loop_sec1 both run there).
static byte sec1LateEchoByte = 0;
static uint32_t sec1LateEchoAtMs = 0;
// 250 ms: the age is taken when loopTask parses the byte, not when it arrived,
// so leave room for a busy loop. Only an identical byte in that time is dropped.
static constexpr uint32_t SEC1_LATE_ECHO_WINDOW_MS = 250;

// How long the opener must report its beam interrupted on a stationary door
// before it is shown as an obstruction. Long enough to skip the few seconds
// the bit lingers after the door stops.
static constexpr uint32_t SEC1_BEAM_HELD_MS = 10000;

void sec1_process_message(uint8_t key, uint8_t value = 0xFF)
{
    switch (key)
    {
    // door button press
    case secplus1Codes::DoorButtonPress:
    {
        ESP_LOGD(TAG, "SEC1 RX 0x30 (door press)");
        manual_recovery();

        if (motionTriggers.bit.doorKey)
        {
            notify_homekit_motion(true);
        }
        break;
    }

    // door button release
    case secplus1Codes::DoorButtonRelease:
    {
        // wall panel is sending out 0x31 (Door Button Release) when it starts up
        // but also on release of door button
        ESP_LOGD(TAG, "SEC1 RX 0x31 (door release)");
        // Possible power up of 889LM
        if (doorState == (GarageDoorCurrentState)0xFF)
        {
            wallPanelBooting = true;
        }
        break;
    }

    // light button press
    case secplus1Codes::LightButtonPress:
    {
        ESP_LOGD(TAG, "SEC1 RX 0x32 (light press)");
        manual_recovery();
        break;
    }

    // light button release
    case secplus1Codes::LightButtonRelease:
    {
        ESP_LOGD(TAG, "SEC1 RX 0x33 (light release)");
        break;
    }

    // lock button press
    case secplus1Codes::LockButtonPress:
    {
        ESP_LOGD(TAG, "SEC1 RX 0x34 (lock press)");
        break;
    }

    // lock button release
    case secplus1Codes::LockButtonRelease:
    {
        ESP_LOGD(TAG, "SEC1 RX 0x35 (lock release)");
        break;
    }

    // Door moving - only seen with 0x37 panels
    case secplus1Codes::QueryDoorMovingStatus:
    {
        static uint8_t previous = 0xFF;
        if (value != previous)
        {
            ESP_LOGD(TAG, "SEC1 RX 0x40 (door moving) value changed from 0x%02X to 0x%02X", previous, value);
            previous = value;
            // detach delayReset: site below is inside the commented-out 398LM
            // 0x37-panel block — not analysed (dead code).
            /* Removing this section as testing with 398LM (a 0x37 wall panel) was never successful.
            static Ticker delayReset = Ticker();
            if (bitRead(value, 7))
            {
                delayReset.detach();
                door_moving = true;
            }
            else
            {
                // Delay reset of door moving flag for a couple of seconds... to allow
                // us to detect the new state of the door. It will also be reset immediately
                // if we detect door has stopped (handled elsewhere)
                delayReset.once_ms(2 * 1000, []()
                                   { door_moving = false; });
            }
            */
        }
        break;
    }

    // Unknown status packet
    case secplus1Codes::QueryUnknownStatus_0x53:
    {
        static uint8_t previous = 0xFF;
        if (value != previous)
        {
            ESP_LOGD(TAG, "SEC1 RX 0x53 (Unknown) value changed from 0x%02X to 0x%02X", previous, value);
            previous = value;
        }
        break;
    }

    // Sent by 0x37 panels, values returned are unknown
    case secplus1Codes::QueryDoorStatus_0x37:
    {
        static uint8_t previous = 0xFF;
        if (value != previous)
        {
            ESP_LOGD(TAG, "SEC1 RX 0x37 (Unknown) value changed from 0x%02X to 0x%02X", previous, value);
            previous = value;
        }
        /* Removing this section as testing with 398LM (a 0x37 wall panel) was never successful.
        // ESPhome firmware will peek queue looking for TOGGLE_LOCK_PRESS
        // If yes then process it instead of sending door status request.
        // WHY??? I do not know
        PacketAction pkt_ac;
        if (txQueuePeek(&pkt_ac) && pkt_ac.pkt.m_data.type == PacketDataType::Lock && pkt_ac.pkt.m_data.value.lock.pressed)
        {
            if (transmitSec1(secplus1Codes::LockButtonPress))
            {
                // Successfully sent, so remove TX packet from the queue
                txQueuePop(&pkt_ac);
                // ESP_LOGI(TAG, "SEC1 TX sent LOCK button press");
            }
            else
            {
                ESP_LOGI(TAG, "SEC1 TX failed to send LOCK button press");
            }
        }
        else
        {
            // If door moving or no more frequently than once every 10 seconds, inject door status request
            static _millis_t last_status_query = 0;
            if (door_moving || (_millis() - last_status_query > 10000))
            {
                // Write directly rather than go through all checking done by transmitSec1()
                sw_serial.write(secplus1Codes::QueryDoorStatus);
                // timestamp tx
                last_tx = last_status_query = _millis();
            }
        }
        */
        break;
    }

    // door status
    case secplus1Codes::QueryDoorStatus:
    {
        // 0x5X = stopped
        // 0x0X = moving
        // upper nibble should be 0x5 or 0x0 (DK reported 0x1)
        // sec+1 doors sometimes report wrong door status
        // back to original code, MJS 8/14/2025 confirmed logging
        // it could report a valid byte but its not really valid
        // ie: opening when its already open
        static uint8_t prevDoor = 0xFF;          // Initialize to invalid value
        if (prevDoor != value && !is_0x37_panel) // don't require two back-to-back if 0x37 panel
        {
            prevDoor = value;
            break;
        }

        // mask off door status bits
        value = (value & 0x7);
        // 000 0x0 stopped
        // 001 0x1 opening
        // 010 0x2 open
        // 100 0x4 closing
        // 101 0x5 closed
        // 110 0x6 stopped

        GarageDoorCurrentState current_state = garage_door.current_state;
        switch (value)
        {
        case 0x00:
            if (garage_door.current_state == CURR_CLOSED || garage_door.current_state == CURR_OPEN)
            {
                ESP_LOGI(TAG, "Ignoring invalid door state change from %s to STOPPED (0x00)", (garage_door.current_state == CURR_CLOSED) ? "CLOSED" : "OPEN");
                break;
            }
            current_state = GarageDoorCurrentState::CURR_STOPPED;
            // door_moving = false;
            break;
        case 0x01:
            if (garage_door.current_state == CURR_OPEN)
            {
                ESP_LOGI(TAG, "Ignoring invalid door state change from OPEN to OPENING");
                break;
            }
            current_state = GarageDoorCurrentState::CURR_OPENING;
            break;
        case 0x02:
            current_state = GarageDoorCurrentState::CURR_OPEN;
            // door_moving = false;
            break;
        // no 0x03 known
        case 0x04:
            if (garage_door.current_state == CURR_CLOSED)
            {
                ESP_LOGI(TAG, "Ignoring invalid door state change from CLOSED to CLOSING");
                break;
            }
            current_state = GarageDoorCurrentState::CURR_CLOSING;
            break;
        case 0x05:
            current_state = GarageDoorCurrentState::CURR_CLOSED;
            // door_moving = false;
            break;
        case 0x06:
            if (garage_door.current_state == CURR_CLOSED || garage_door.current_state == CURR_OPEN)
            {
                ESP_LOGI(TAG, "Ignoring invalid door state change from %s to STOPPED (0x06)", (garage_door.current_state == CURR_CLOSED) ? "CLOSED" : "OPEN");
                break;
            }
            current_state = GarageDoorCurrentState::CURR_STOPPED;
            // door_moving = false;
            break;
        default:
            ESP_LOGE(TAG, "SEC1 RX Got unknown \"value\" for door state");
            current_state = (GarageDoorCurrentState)0xFF;
            break;
        }
        update_door_state(current_state);

        if (!comms_status_done)
        {
            ESP_LOGI(TAG, "GDO initialization complete, status received (%lldms)", (uint64_t)(comms_status_start ? (_millis() - comms_status_start) : 0));
            comms_status_done = true;
        }
        break;
    }

    // obstruction states
    case secplus1Codes::QueryObstructionStatus:
    {
        // 0x00         No obstruction
        // 0x00 -> 0x04 Obstruction beam broken, implies motion
        // 0x04 -> 0x01 Stable obstruction
        // 0x01 -> 0x04 Obstruction removed, implies motion
        // 0x04 -> 0x00 No obstruction

        static uint8_t prevObstruction = 0xFF; // Initialize to invalid value
        if (value != prevObstruction)
        {
            ESP_LOGD(TAG, "0x39 (obstruction) value changed from 0x%02X to 0x%02X", prevObstruction, value);
            prevObstruction = value;
            // Handle obstruction from status packet if pin-based detection not used
            if (!garage_door.pinModeObstructionSensor)
            {
                // Reported value has changed
                bool status_obstructed = bitRead(value, 0);
                bool status_motion = bitRead(value, 2);
                if (garage_door.obstructed != status_obstructed)
                {
                    // Obstruction state changed
                    ESP_LOGI(TAG, "Obstruction: %s (Status packet) (%s)", status_obstructed ? "Obstructed" : "Clear", timeString());
                    notify_homekit_obstruction(status_obstructed);
                    digitalWrite(STATUS_OBST_PIN, !status_obstructed);
                }
                if (motionTriggers.bit.obstruction && status_motion)
                {
                    // User want to trigger motion sensor based on obstruction beam
                    notify_homekit_motion(true);
                }
            }
        }

        // Beam reported interrupted (bit 2) for a sustained time on a door
        // that is not moving is an obstruction too, not just motion. Measured
        // 2026-12-11: with debug logging on and no sun, 0x39 stayed 0x00
        // through an open, a wait and a close; with the sun on the photo-eye
        // it read 0x04 for minutes on an open door, the opener refused a
        // normal close, and the firmware still reported "clear". Display
        // only: nothing gates a door command on garage_door.obstructed.
        if (!garage_door.pinModeObstructionSensor)
        {
            static uint32_t beamSinceMs = 0; // 0 = not timing
            static bool beamHeld = false;
            const GarageDoorCurrentState cs = garage_door.current_state;
            const bool stationary = (cs == GarageDoorCurrentState::CURR_OPEN ||
                                     cs == GarageDoorCurrentState::CURR_CLOSED ||
                                     cs == GarageDoorCurrentState::CURR_STOPPED);
            if (!bitRead(value, 2))
            {
                beamSinceMs = 0;
                if (beamHeld)
                {
                    beamHeld = false;
                    // The change handler above has normally cleared it already.
                    if (garage_door.obstructed && !bitRead(value, 0))
                    {
                        ESP_LOGI(TAG, "Obstruction: Clear (beam restored) (%s)", timeString());
                        notify_homekit_obstruction(false);
                        digitalWrite(STATUS_OBST_PIN, true);
                    }
                }
            }
            else if (beamHeld)
            {
                // Still interrupted. The change handler above clears the flag
                // whenever bit 0 drops (0x05 -> 0x04); put it back.
                if (!garage_door.obstructed)
                {
                    notify_homekit_obstruction(true);
                    digitalWrite(STATUS_OBST_PIN, false);
                }
            }
            else if (!stationary)
            {
                // Bit 2 is normal while the door moves; do not time across travel.
                beamSinceMs = 0;
            }
            else
            {
                const uint32_t nowMs = (uint32_t)_millis();
                if (beamSinceMs == 0)
                {
                    beamSinceMs = nowMs ? nowMs : 1u;
                }
                else if ((uint32_t)(nowMs - beamSinceMs) >= SEC1_BEAM_HELD_MS)
                {
                    beamHeld = true;
                    if (!garage_door.obstructed)
                    {
                        ESP_LOGI(TAG, "Obstruction: Obstructed (beam interrupted for %lus on a stationary door) (%s)",
                                 (unsigned long)(SEC1_BEAM_HELD_MS / 1000u), timeString());
                        notify_homekit_obstruction(true);
                        digitalWrite(STATUS_OBST_PIN, false);
                    }
                }
            }
        }
        break;
    }

    // light & lock
    case secplus1Codes::QueryLightLockStatus:
    {
        // only use for real sec1 comms debugging, its just too chatty
        // ESP_LOGD(TAG, "SEC1 RX 0x3A value: 0x%02X", value);

        // upper nibble should be 0x5 or 0x1
        // make sure 2 same in a row
        // MJS 8/14/2025 during logging observed this situation

        static uint8_t prevLightLock = 0xFF;  // for two-in-a-row detection
        static uint8_t lastLightState = 0xff; // for change detection
        if (TTCtimer.active())
        {
            // As we flash lights during TTC delay, avoid lots of updates to clients
            ESP_LOGV(TAG, "Ignoring light/lock status change during time-to-close delay");
            prevLightLock = lastLightState = 0xFF;
            break;
        }
        else if (lastLightState == 0xFF)
        {
            // Force update of light state in any listening client
            last_reported_garage_door.light = !garage_door.light;
        }

        if (value != prevLightLock)
        {
            prevLightLock = value;
            break;
        }

        uint8_t lightState = bitRead(value, 2);
        uint8_t lockState = !bitRead(value, 3);

        // light state change?
        if (lightState != lastLightState)
        {
            ESP_LOGI(TAG, "Light: %s (%s)", lightState ? "On" : "Off", timeString());
            lastLightState = lightState;
            notify_homekit_light((bool)lightState);
            __atomic_store_n(&lightCmdPending, 0u, __ATOMIC_RELEASE);
            // Force the web UI (SSE delta) to pick up the real light state.
            last_reported_garage_door.light = !garage_door.light;
            if (motionTriggers.bit.lightKey)
            {
                notify_homekit_motion(true);
            }
        }

        // lock status
        static uint8_t lastLockState = 0xff;
        // lock state change?
        if (lockState != lastLockState)
        {
            ESP_LOGI(TAG, "Remotes lock: %s (%s)", LOCK_STATE(lockState), timeString());
            lastLockState = lockState;

            if (lockState)
            {
                garage_door.current_lock = CURR_LOCKED;
                garage_door.target_lock = TGT_LOCKED;
            }
            else
            {
                garage_door.current_lock = CURR_UNLOCKED;
                garage_door.target_lock = TGT_UNLOCKED;
            }
            notify_homekit_target_lock(garage_door.target_lock);
            notify_homekit_current_lock(garage_door.current_lock);
            __atomic_store_n(&lockCmdPending, 0u, __ATOMIC_RELEASE);
            // Force the web UI (SSE delta) to pick up the real lock state.
            last_reported_garage_door.current_lock = (LockCurrentState)0xFF;
            if (motionTriggers.bit.lockKey)
            {
                notify_homekit_motion(true);
            }
        }
        break;
    }
    default:
    {
        ESP_LOGD(TAG, "SEC1 RX 0x%02X (unknown)", key);
        break;
    }
    }
}

bool process_send_queue()
{
    // PROCESS TRANSMIT QUEUE
    //
    PacketAction pkt_ac;
    uint32_t msgs;
    static uint32_t retryCount = 0;

    // Immediately return if there is nothing in the TX queue to process
    if ((msgs = txQueueCount()) == 0)
        return true;

    // Four packets is normal (e.g. sequence of light release after a TTC delay flash period)
    // But more than that may indicate a problem
    if (msgs > 8)
        ESP_LOGW(TAG, "WARNING: message packets in TX queue is > 8 (%lu)", msgs);

    txQueuePeek(&pkt_ac); // No need to check return value, we know queue is not empty

    bool okToSend = false;
    if ((_millis() - last_tx) >= std::max((uint32_t)tx_minimum_delay, (uint32_t)pkt_ac.delay))
    {
        okToSend = true;
    }

    // if there is a wall panel, need to make sure the clear to send timing is met
    // This will always be false for Sec+ 2.0 doors
    if (wallPanelDetected)
    {
        // set in ISR (SET on RX of START BIT)
        if (isRxPending())
        {
            clearToSend = false;
            ESP_LOGD(TAG, "SEC1 TX late detection isRxPending");
        }

        // close the tx window after Xms from start msg received
        if ((_millis() - msg_start) >= SECPLUS1_TX_WINDOW_CLOSE)
        {
            clearToSend = false;
        }
        okToSend &= clearToSend;
    }

    // meets our timing requirements
    if (okToSend)
    {
        if (process_PacketAction(pkt_ac))
        {
            // success, reset retry count
            retryCount = 0;
            // Remove TX packet from the queue
            txQueuePop(&pkt_ac);
        }
        else
        {
            if (retryCount++ < MAX_COMMS_RETRY)
            {
                if (doorControlType == 1)
                    ESP_LOGD(TAG, "SEC1 TX send [0x%02X] failed, will retry. retryCount at %d", pkt_ac.pkt.m_data.value.cmd, retryCount);
                else
                    ESP_LOGD(TAG, "SEC2 TX send failed, will retry. retryCount at %d", retryCount);

                // get out now, leaving the TX packet on the queue.
                return false;
            }
            else
            {
                // Rate-limit the per-packet "exceeded max retry" log. During
                // a normal obstructed-close event the wall-panel emulator
                // can hammer the bus for 10+ seconds with no GDO ACKs,
                // emitting ~45 identical ESP_LOGE lines that flood the
                // device's 16 KB ring buffer and wrap out preceding
                // user-action context (door state transitions, light
                // toggles, motion clears) before /showlog can be fetched.
                // Pattern matches the v46 SSE buffer-full rate-limit:
                // log immediately on the first failure, suppress for 5 s,
                // then emit one summary line per subsequent 5 s window
                // with a count of the suppressed events. Same packet's
                // delivery semantics unchanged — only the log cadence.
                static uint32_t lastSec1FailLogMs = 0;
                static uint32_t sec1FailSuppressed = 0;
                const uint32_t nowMs = (uint32_t)_millis();
                const uint32_t deltaMs = (lastSec1FailLogMs == 0) ? UINT32_MAX
                                                                  : (nowMs - lastSec1FailLogMs);
                if (deltaMs > 5000UL)
                {
                    // log-audit-20260515-011 enrichment: capture the four root-cause
                    // attribution fields that are otherwise lost when the retry-loop
                    // gives up — cmd byte (which wall-button packet), retries (always
                    // MAX_COMMS_RETRY here, logged explicitly for self-documenting),
                    // bus_silent (gap since last full RX message — large value implies
                    // RX-starved bus, small implies collision), cts (clearToSend gate
                    // state), rx_pending (in-flight RX byte at decision time).
                    const uint32_t busSilentMs = (uint32_t)(_millis() - msg_complete);
                    const int ctsFlag = clearToSend ? 1 : 0;
                    const int rxPendingFlag = isRxPending() ? 1 : 0;
                    if (sec1FailSuppressed > 0)
                    {
                        ESP_LOGE(TAG, "SEC%d TX send failed, exceeded max retry [cmd=0x%02X retries=%d bus_silent=%ums cts=%d rx_pending=%d] [+%u suppressed in last %ums — obstructed door / busy bus]",
                                 doorControlType, pkt_ac.pkt.m_data.value.cmd, retryCount, (unsigned)busSilentMs, ctsFlag, rxPendingFlag,
                                 (unsigned)sec1FailSuppressed, (unsigned)deltaMs);
                    }
                    else
                    {
                        ESP_LOGE(TAG, "SEC%d TX send failed, exceeded max retry [cmd=0x%02X retries=%d bus_silent=%ums cts=%d rx_pending=%d]",
                                 doorControlType, pkt_ac.pkt.m_data.value.cmd, retryCount, (unsigned)busSilentMs, ctsFlag, rxPendingFlag);
                    }
                    lastSec1FailLogMs = nowMs;
                    sec1FailSuppressed = 0;
                }
                else
                {
                    sec1FailSuppressed++;
                }
                retryCount = 0;
                // Remove TX packet from the queue
                txQueuePop(&pkt_ac);
            }
        }
    }
    return true;
}

#ifdef ESP32
void receiveErrorHandler(hardwareSerial_error_t error)
{
    // ESP_LOGD(TAG, "-- onReceiveError: [ERR#%d:%s]", error, uartErrorStrings[error]);

    if (error == hardwareSerial_error_t::UART_PARITY_ERROR)
    {
        // LOOKS LIKE THE BYTE THE ERROR HAPPENS ON, IS NOT
        // PLACED IN THE RECEIVE BUFFER
        // might need to post in espressif to find out
    }
}
#endif

void comms_loop_sec1()
{
    static bool reading_msg = false;
    static uint8_t sec1cmd = 0;
    static uint8_t syncByteCount = 0;
    _millis_t current_millis = _millis();

    // CTS timer
    // when wall panel present, need 5ms elapsed after last complete message arrives.
    // if one arrives before that (ie multiple in rx buffers, the msg_complete time stamp is reset)
    if (!clearToSend)
    {
        // open the tx window
        if ((current_millis - msg_complete) >= SECPLUS1_TX_WINDOW_OPEN)
        {
            clearToSend = true;
        }
    }

readIn:
    while (Sec1Serial.available())
    {
        uint8_t ser_byte = Sec1Serial.read();

        isRxPending();       // reading byte so clear flag
        clearToSend = false; // any RX bytes reset clearToSend

        // this byte is received with invalid parity
        // it is sent when there is no buss traffic (need to look at it with scope)
        if (ser_byte == 0xFF)
        {
            syncByteCount++;
            if (syncByteCount == 10)
            {
                syncByteCount = 0;
                // alternate way to detect no wall panel
                // not in use as of now
                // but could start emulator here
                ESP_LOGV(TAG, "SEC1 RX received 10 GDO Sync bytes(0xFF)");
            }
            // reset start of message (just incase somehow is 2nd byte)
            reading_msg = false;
            continue;
        }

#ifdef ESP8266
        // parity check on byte (only available of SoftwareSerial)
        if (Sec1Serial.readParity() != Sec1Serial.parityEven(ser_byte))
        {
            if (reading_msg)
                ESP_LOGD(TAG, "SEC1 RX Parity error on 2nd byte of poll msg [0x%02X:0x%02X]", sec1cmd, ser_byte);
            else
                ESP_LOGD(TAG, "SEC1 RX Parity error [0x%02X]", ser_byte);

            // toss message, start over
            reading_msg = false;
            continue;
        }
#endif

        if (ser_byte == secplus1Codes::QueryDoorStatus_0x37 && !reading_msg)
        {
            if (!is_0x37_panel)
            {
                // An older digital wall panel that send different sequence of codes
                is_0x37_panel = true;
                ESP_LOGW(TAG, "Detected a 0x37 digital wall panel, NOT SUPPORTED");
                ESP_LOGW(TAG, "Consider replacing your wall panel with a LiftMaster 889LM panel");
            }
        }

        // upper nibble always 0x3 for press/release/poll bytes (0x30 - 0x3A)
        // no GDO response has upper nibble 0x3, and its validated in sec1_process_message()
        // if a byte comes in as 0x3x even if reading 2 byte message, start over
        switch (ser_byte)
        {
        // Single byte... Commands sent by a wall panel or ourselves...
        case secplus1Codes::DoorButtonPress:
        case secplus1Codes::DoorButtonRelease:
        case secplus1Codes::LightButtonPress:
        case secplus1Codes::LightButtonRelease:
        case secplus1Codes::LockButtonPress:
        case secplus1Codes::LockButtonRelease:
        {
            if (sec1LateEchoByte != 0)
            {
                const bool ours = (sec1LateEchoByte == ser_byte) &&
                                  ((uint32_t)((uint32_t)_millis() - sec1LateEchoAtMs) < SEC1_LATE_ECHO_WINDOW_MS);
                sec1LateEchoByte = 0; // one byte only, whether or not it matched
                if (ours)
                {
                    ESP_LOGI(TAG, "SEC1 RX late echo of our own 0x%02X ignored", ser_byte);
                    reading_msg = false;
                    break;
                }
            }
            sec1_process_message(ser_byte);
            reading_msg = false; // reset start of message
            break;
        }
        // Double byte... Commands sent by a wall panel or ourselves, plus reply from GDO...
        case secplus1Codes::QueryDoorStatus_0x37:
        case secplus1Codes::QueryDoorMovingStatus:
        case secplus1Codes::QueryUnknownStatus_0x53:
        case secplus1Codes::QueryDoorStatus:
        case secplus1Codes::QueryObstructionStatus:
        case secplus1Codes::QueryLightLockStatus:
        {
            // if we already waiting for a GDO response, and got a new poll...
            if (reading_msg)
            {
                ESP_LOGD(TAG, "SEC1 RX Prior 0x%02X poll msg incomplete, received 0x%02X but lost GDO response", sec1cmd, ser_byte);
            }
            sec1cmd = ser_byte;
            msg_start = current_millis; // timestamp begining of message
            reading_msg = true;
            break;
        }
        default:
        {
            if (reading_msg)
            {
                // received byte is the response from the sec1 command we sent
                msg_complete = current_millis; // timestamp receipt of GDO response to poll command
                static _millis_t lastTime = msg_complete;
                ESP_LOGV(TAG, "SEC1 RX IDLE:%lums - MSG: 0x%02X:0x%02X (%lums)", (uint32_t)(msg_complete - lastTime), sec1cmd, ser_byte, (uint32_t)(msg_complete - msg_start));
                lastTime = msg_complete;

                sec1_process_message(sec1cmd, ser_byte);
                reading_msg = false; // reset start of message
            }
            else
            {
                ESP_LOGD(TAG, "SEC1 RX invalid cmd byte 0x%02X", ser_byte);
            }
            break;
        }
        } // end of switch()
    }; // end of while()

    // this happens occasionally (a byte came in somehow during above while loop, during testing it was only ever 1 byte)
    if (Sec1Serial.available())
    {
        // ESP_LOGD(TAG, "SEC1 RX available() is true after the while!!!");
        goto readIn;
    }

    if (reading_msg && (uint32_t)(current_millis - msg_start) > SECPLUS1_RX_MESSAGE_TIMEOUT)
    {
        // waited too long for a reply, assume not coming.
        ESP_LOGD(TAG, "SEC1 RX Prior 0x%02X poll msg incomplete, timeout %ldms waiting GDO response", sec1cmd, (uint32_t)(current_millis - msg_start));
        reading_msg = false;
    }

    if (reading_msg == true || isRxPending())
    {
        // exit now as its not a good time to send as RX bits are incoming
        return;
    }

    if (process_send_queue())
    {
        // check for wall panel and provide emulator
        wallPlate_Emulation();
    }

    if (!comms_status_done && comms_status_start && (_millis() - comms_status_start) > COMMS_STATUS_TIMEOUT)
    {
        ESP_LOGW(TAG, "Garage door is not responding to initialization sequence (timeout after %dms)", COMMS_STATUS_TIMEOUT);
        comms_status_start = 0;
    }
}

/****************************************************************************
 * Sec+ 2.0 loop functions.
 */
void comms_loop_sec2()
{
    if (sw_serial.available())
    {
        uint8_t ser_data = sw_serial.read();
        // spin on receiving data until the whole packet has arrived
        // If we don't have a full packet yet, bail out now.
        if (!reader.push_byte(ser_data))
            return;

        static _millis_t lastStatusPkt = 0;
        // We have a full packet, process it.
        Packet pkt = Packet(reader.fetch_buf());
        pkt.print();

        switch (pkt.m_pkt_cmd)
        {
        case PacketCommand::Status:
        {
            lastStatusPkt = _millis();
            GarageDoorCurrentState current_state = garage_door.current_state;
            switch (pkt.m_data.value.status.door)
            {
            case DoorState::Open:
                current_state = GarageDoorCurrentState::CURR_OPEN;
                break;
            case DoorState::Closed:
                current_state = GarageDoorCurrentState::CURR_CLOSED;
                break;
            case DoorState::Stopped:
                current_state = GarageDoorCurrentState::CURR_STOPPED;
                break;
            case DoorState::Opening:
                current_state = GarageDoorCurrentState::CURR_OPENING;
                break;
            case DoorState::Closing:
                current_state = GarageDoorCurrentState::CURR_CLOSING;
                break;
            default:
                ESP_LOGE(TAG, "Got unknown Sec+2.0 door state: %d", pkt.m_data.value.status.door);
                current_state = (GarageDoorCurrentState)0xFF;
                break;
            }
            update_door_state(current_state);

            if (pkt.m_data.value.status.light != garage_door.light)
            {
                ESP_LOGD(TAG, "Light: %s (%s)", pkt.m_data.value.status.light ? "On" : "Off", timeString());
                notify_homekit_light(pkt.m_data.value.status.light);
                // Our own set_light() is normally confirmed by this status reply
                // (send_get_status), not by a Light packet.
                __atomic_store_n(&lightCmdPending, 0u, __ATOMIC_RELEASE);
            }

            LockCurrentState current_lock;
            LockTargetState target_lock;
            if (pkt.m_data.value.status.lock)
            {
                current_lock = CURR_LOCKED;
                target_lock = TGT_LOCKED;
            }
            else
            {
                current_lock = CURR_UNLOCKED;
                target_lock = TGT_UNLOCKED;
            }
            if (current_lock != garage_door.current_lock)
            {
                ESP_LOGD(TAG, "Remotes lock: %s (%s)", LOCK_STATE(current_lock), timeString());
                notify_homekit_target_lock(target_lock);
                notify_homekit_current_lock(current_lock);
                __atomic_store_n(&lockCmdPending, 0u, __ATOMIC_RELEASE);
                // Force the web UI (SSE delta) to pick up the real lock state.
                last_reported_garage_door.current_lock = (LockCurrentState)0xFF;
            }

            // Handle obstruction from status packet if pin-based detection not available
            if (!garage_door.pinModeObstructionSensor)
            {
                // Status packet obstruction field is inverted: 1=clear, 0=obstructed
                bool status_obstructed = !pkt.m_data.value.status.obstruction;
                if (garage_door.obstructed != status_obstructed)
                {
                    ESP_LOGD(TAG, "Obstruction: %s (Status packet) (%s)", status_obstructed ? "Obstructed" : "Clear", timeString());
                    notify_homekit_obstruction(status_obstructed);
                    digitalWrite(STATUS_OBST_PIN, !status_obstructed);
                    if (status_obstructed && motionTriggers.bit.obstruction)
                    {
                        notify_homekit_motion(true);
                    }
                }
            }

            if (!comms_status_done && comms_status_start)
            {
                ESP_LOGI(TAG, "GDO initialization complete, status received (%lldms)", (uint64_t)(_millis() - comms_status_start));
                comms_status_done = true;
                send_get_battery();
            }
            break;
        }

        case PacketCommand::MotorOn:
        {
            // If we get a MotorOn packet then the door is moving, either opening or closing.
            // If our state does not reflect opening or closing then we missed the packet (error reading the serial port?)
            switch (garage_door.current_state)
            {
            case GarageDoorCurrentState::CURR_STOPPED:
                // Started moving from stopped (half open) so we cannot deduce direction it is moving
            case GarageDoorCurrentState::CURR_OPENING:
            case GarageDoorCurrentState::CURR_CLOSING:
                // Opening or closing is good... we already know which direction it is moving.
                break;
            case GarageDoorCurrentState::CURR_OPEN:
                // If last known state was open, then we missed that packet and should be in closing state.
                ESP_LOGI(TAG, "Door moving from OPEN state but we missed the notification packet. Update our state to CLOSING");
                update_door_state(GarageDoorCurrentState::CURR_CLOSING);
                break;
            case GarageDoorCurrentState::CURR_CLOSED:
                // If last known state was open, then we missed that packet and should be in closing state.
                ESP_LOGI(TAG, "Door moving from CLOSED state but we missed the notification packet. Update our state to OPENING");
                update_door_state(GarageDoorCurrentState::CURR_OPENING);
                break;
            default:
                break;
            } // end switch
            break;
        }

        case PacketCommand::Lock:
        {
            LockTargetState lock = garage_door.target_lock;
            switch (pkt.m_data.value.lock.lock)
            {
            case LockState::Off:
                lock = TGT_UNLOCKED;
                break;
            case LockState::On:
                lock = TGT_LOCKED;
                break;
            case LockState::Toggle:
                if (lock == TGT_LOCKED)
                {
                    lock = TGT_UNLOCKED;
                }
                else
                {
                    lock = TGT_LOCKED;
                }
                // Send a get status to make sure we are in sync
                send_get_status();
                break;
            }
            if (lock != garage_door.target_lock)
            {
                ESP_LOGD(TAG, "Lock Cmd %d", lock);
                notify_homekit_target_lock(lock);
                __atomic_store_n(&lockCmdPending, 0u, __ATOMIC_RELEASE);
                if (motionTriggers.bit.lockKey)
                {
                    notify_homekit_motion(true);
                }
            }
            break;
        }

        case PacketCommand::Light:
        {
            bool l = garage_door.light;
            manual_recovery();
            switch (pkt.m_data.value.light.light)
            {
            case LightState::Off:
                l = false;
                break;
            case LightState::On:
                l = true;
                break;
            case LightState::Toggle:
            case LightState::Toggle2:
                l = !garage_door.light;
                // Send a get status to make sure we are in sync
                send_get_status();
                break;
            }
            if (l != garage_door.light)
            {
                ESP_LOGD(TAG, "Light Cmd %s", l ? "On" : "Off");
                notify_homekit_light(l);
                __atomic_store_n(&lightCmdPending, 0u, __ATOMIC_RELEASE);
                if (motionTriggers.bit.lightKey)
                {
                    notify_homekit_motion(true);
                }
            }
            break;
        }

        case PacketCommand::Motion:
        {
            ESP_LOGD(TAG, "Motion Detected");
            // We got a motion message, so we know we have a motion sensor
            // If it's not yet enabled, add the service
            if (!garage_door.has_motion_sensor)
            {
                ESP_LOGI(TAG, "Detected new Motion Sensor. Enabling Service");
                garage_door.has_motion_sensor = true;
                motionTriggers.bit.motion = 1;
                userConfig->set(cfg_motionTriggers, motionTriggers.asInt);
                ESP8266_SAVE_CONFIG();
#ifdef ESP8266
                enable_service_homekit_motion(true);
#else
                enable_service_homekit_motion(false); // ESP32 with HomeSpan can do this without reboot
#endif
            }

            if (motionTriggers.bit.motion)
            {
                if (!garage_door.light && !garage_door.motion)
                {
                    // If motion sensor triggered we expect the light to be on. If we don't think light is on,
                    // and we are transitioning from no motion, then send a request to retrieve GDO status,
                    send_get_status();
                }
                // When we get the motion detect message, notify HomeKit.
                notify_homekit_motion(true);
            }
            break;
        }

        case PacketCommand::DoorAction:
        {
            ESP_LOGD(TAG, "Door Action");
            if (pkt.m_data.value.door_action.pressed)
            {
                manual_recovery();
            }
            if (pkt.m_data.value.door_action.pressed && motionTriggers.bit.doorKey)
            {
                notify_homekit_motion(true);
            }
            break;
        }

        case PacketCommand::Battery:
        {
            garage_door.batteryState = (uint8_t)pkt.m_data.value.battery.state;
            break;
        }

        case PacketCommand::Openings:
        {
            if (pkt.m_data.value.openings.flags == 0)
            {
                // Apparently flags must be zero... to indicate a reply to our request
                garage_door.openingsCount = pkt.m_data.value.openings.count;
            }
            break;
        }

        case PacketCommand::GetStatus:
        case PacketCommand::GetOpenings:
        case PacketCommand::GetBattery:
        {
            // Silently ignore.
            break;
        }

        case PacketCommand::Obst1:
        case PacketCommand::Obst2:
        {
            // The messages indicate some movement across the obstruction sensors.
            if (motionTriggers.bit.obstruction)
            {
                notify_homekit_motion(true);
            }
            break;
        }

        case PacketCommand::SetTtc:
        {
            uint16_t secs = pkt.m_data.value.set_ttc.seconds;
            if (secs >= 60)
            {
                ESP_LOGI(TAG, "Set built-in automatic time-to-close to %d seconds", secs);
                garage_door.builtInTTC = secs;
                userConfig->set(cfg_builtInTTC, secs);
                ESP8266_SAVE_CONFIG();
            }
            else
            {
                ESP_LOGI(TAG, "Ignore request to set automatic time-to-close to %d seconds as less than 60 seconds", secs);
            }
            break;
        }

        case PacketCommand::UpdateTtc:
        {
            // We may receive a series of these while the door is open and it is counting down to a close.
            // The first one will be highest and match what the GDO thinks is the TTC close.
            // The last one (or two) will be zero seconds, indicating door is about to close (will start warning sequence)
            uint16_t secs = pkt.m_data.value.update_ttc.seconds;
            if (secs > 60 && secs > userConfig->getBuiltInTTC())
            {
                // If higher than what we have saved, then we need to update our saved value.
                ESP_LOGI(TAG, "Update built-in automatic time-to-close to %d seconds", secs);
                garage_door.builtInTTC = secs;
                userConfig->set(cfg_builtInTTC, secs);
                ESP8266_SAVE_CONFIG();
            }

            if ((garage_door.current_state == GarageDoorCurrentState::CURR_OPENING || garage_door.current_state == GarageDoorCurrentState::CURR_OPEN) && secs > 0)
            {
                garage_door.builtInTTCremaining = secs;
                garage_door.builtInTTChold = false;
                if (!builtInTTCcountdown.active())
                {
                    ESP_LOGI(TAG, "Start automatic close countdown timer");
                    // start a timer that will count down number of seconds remaining in built-in automatic close timer.
                    // detach builtInTTCcountdown (inside lambda below): self-detach when
                    // the countdown reaches zero. Distinct from TTCtimer; no force-close
                    // interaction.
                    builtInTTCcountdown.attach_ms(1000, []()
                                                  { if (garage_door.builtInTTChold) return;
                                                    if (--garage_door.builtInTTCremaining == 0)builtInTTCcountdown.detach(); });
                }
            }
            else
            {
                cancel_builtin_TTC_countdown();
            }

            break;
        }

        case PacketCommand::CancelTtc:
        {
            switch (pkt.m_data.value.cancel_ttc.state)
            {
            case CancelTtcState::Cancel:
            {
                cancel_builtin_TTC_countdown();
                garage_door.builtInTTC = 0;
                userConfig->set(cfg_builtInTTC, 0);
                ESP8266_SAVE_CONFIG();
                break;
            }
            case CancelTtcState::Hold:
            {
                if (builtInTTCcountdown.active())
                {
                    garage_door.builtInTTChold = !garage_door.builtInTTChold;
                    ESP_LOGI(TAG, "Automatic close time-to-close hold %s %d seconds remaining", garage_door.builtInTTChold ? "at" : "released at", garage_door.builtInTTCremaining);
                }
                else
                {
                    garage_door.builtInTTChold = false;
                    ESP_LOGI(TAG, "Received unexpected CancelTtc hold as countdown not active");
                }
                break;
            }
            default:
            {
                ESP_LOGI(TAG, "Unknown CancelTtc state: 0x%0X", pkt.m_data.value.cancel_ttc.state);
                break;
            }
            }
            break;
        }

        case PacketCommand::Pair2Resp:
        {
            // Received in confirmation of a SetTtc, whether set by us or someone else.
            uint16_t secs = pkt.m_data.value.pair2resp.seconds;
            if (secs > 60 && secs != userConfig->getBuiltInTTC())
            {
                ESP_LOGI(TAG, "Update built-in automatic time-to-close to %d seconds", secs);
                garage_door.builtInTTC = secs;
                userConfig->set(cfg_builtInTTC, secs);
                ESP8266_SAVE_CONFIG();
            }
            break;
        }

        case PacketCommand::Pair3Resp:
        {
            // Received in confirmation of some other action, e.g. CancelTtc.
            // Byte1 values:
            // 0x01: (has different id_code... from wall panel) when door finished opening (after the Pair3resp 0x02, Pair3 and UpdateTtc)
            // 0x02: when door finished opening and there is a TTC active (after a Pair3 and UpdateTtc)
            // 0x09: in response to a CancelTtc command AND ALSO when obstruction sensor changes from blocked to clear
            // 0x0B: when TTC expires and door starts warning sequence (and after an UpdateTtc of zero seconds)
            // 0x0C: at end of warning sequence and door is about to start closing (6-8 seconds after 0x0B received)
            // 0x0E: when obstruction sensor changes clear to blocked
            switch ((Pair3State)pkt.m_data.value.pair3resp.byte1)
            {
            case Pair3State::WallpanelAck:
                break;
            case Pair3State::UpdateAck:
                break;
            case Pair3State::CancelAck:
                break;
            case Pair3State::WarningStart:
                // ESP_LOGI(TAG, "Door close warning sequence start");
                break;
            case Pair3State::WarningEnd:
                // ESP_LOGI(TAG, "Door close warning sequence end");
                break;
            case Pair3State::ObstBlocked:
                break;
            }
            break;
        }

        case PacketCommand::Unknown:
        {
            // Typically occurs if there is a fail-to-decode packet error.  This could be a regular status update.
            // If it has been more than 5 minutes since the last status packet then request GDO to resend one, or
            // if we are in the middle of an open or close sequence as we might have missed the state change to open or closed.
            if (_millis() - lastStatusPkt > (5 * 60 * 1000) ||
                lastStatusPkt == 0 ||
                garage_door.current_state == GarageDoorCurrentState::CURR_OPENING ||
                garage_door.current_state == GarageDoorCurrentState::CURR_CLOSING)
            {
                ESP_LOGD(TAG, "Possibly missed a status packet, requesting GDO to resend");
                send_get_status();
            }
            break;
        }

        default:
            // Log if we get a command that we do not recognize.
            ESP_LOGD(TAG, "Support for %s (0x%04X) packet unimplemented. Ignoring.", PacketCommand::to_string(pkt.m_pkt_cmd), pkt.m_pkt_cmd);
            break;
        }
    }
    else
    {
        // no incoming data, check if we have command queued
        process_send_queue();
    }

    if (!comms_status_done && comms_status_start && (_millis() - comms_status_start) > COMMS_STATUS_TIMEOUT)
    {
        ESP_LOGW(TAG, "Garage door is not responding to initialization sequence, reset Sec+2.0 and try again (timeout after %dms)", COMMS_STATUS_TIMEOUT);
        comms_status_start = 0;
        initialize_gdo_codes(0); // sending a zero will force a new ID code
    }
    else
    {
        // communications with GDO is working...

        static _millis_t checkStatus = 0;
        _millis_t now = _millis();
        if ((now - checkStatus) > COMMS_CHECK_BATTERY)
        {
            // Wall panel sends a GetOpenings and GetBattery request once a day, emulate that behavior.
            checkStatus = now;
            send_get_openings();
            send_get_battery();
        }

        if (rolling_code >= (last_saved_code + MAX_CODES_WITHOUT_FLASH_WRITE))
        {
            save_rolling_code();
        }
    }
}

void comms_loop_drycontact()
{
    static GarageDoorCurrentState previousDoorState = (GarageDoorCurrentState)0xFF;
    if (doorState != previousDoorState)
    {
        previousDoorState = doorState;
        update_door_state(doorState);
    }
}
#endif
void comms_loop()
{
    if (!comms_setup_done)
        return;

    _millis_t current_millis = _millis();

#ifdef ESP32
    // Room Occupancy Clear Timer
    if (garage_door.room_occupied && (current_millis > garage_door.room_occupancy_timeout))
    {
        notify_homekit_room_occupancy(false);
        ESP_LOGI(TAG, "Room occupancy cleared after %d minutes", userConfig->getOccupancyDuration() / 60);
    }
#endif
    // Motion Clear Timer
    if (garage_door.motion && garage_door.motion_timer > 0 && (int32_t)(current_millis - garage_door.motion_timer) >= 0)
    {
        notify_homekit_motion(false);
        ESP_LOGI(TAG, "Motion Cleared after %d seconds", MOTION_TIMER_DURATION / 1000);
    }

#ifndef USE_GDOLIB
    switch (doorControlType)
    {
    case 1:
        comms_loop_sec1();
        break;
    case 2:
        comms_loop_sec2();
        break;
    case 3:
        comms_loop_drycontact();
        break;
    default:
        break;
    }
    obstruction_timer();
#endif // USE_GDOLIB
}

#ifndef USE_GDOLIB
/**************************** CONTROLLER CODE *******************************
 * SECURITY+1.0
 */
// TRANSMIT SEC+1.0 byte
// PERF: takes aprox 14ms-15ms (including delay(5))
bool transmitSec1(byte toSend)
{
    bool noSend = false;
    bool success = false;

    // safety #1
    if (Sec1Serial.available())
    {
        ESP_LOGD(TAG, "SEC1 TX incoming data detected, cannot send right now");
        noSend = true;
    }
    // safety #2
    if (digitalRead(UART_RX_PIN))
    {
        ESP_LOGD(TAG, "SEC1 TX UART_RX_PIN HIGH detected, cannot send right now");
        noSend = true;
    }
    // safety #3
    if (isRxPending())
    {
        ESP_LOGD(TAG, "SEC1 TX isRxPending detected, cannot send right now");
        noSend = true;
    }

    if (noSend == true)
    {
        clearToSend = false;
        return false;
    }

    // sending a poll (889LM emulation)
    bool poll_cmd = (toSend == secplus1Codes::QueryDoorStatus) || (toSend == secplus1Codes::QueryObstructionStatus) || (toSend == secplus1Codes::QueryLightLockStatus);
    // one time poll from (889LM emulation) at end of "power up sequence"
    poll_cmd = poll_cmd || (toSend == secplus1Codes::QueryUnknownStatus_0x53);
    // if not a poll command (and polls are only with wall panel emulation enabled),
    // disable disable rx (allows for cleaner tx, and no echo)
    if (!poll_cmd)
    {
        // Use LED to signal activity
        led.flash(FLASH_ACTIVITY_MS);

        // TODO testing without disable
        // disable RX
        // sw_serial.enableRx(false);

        if (!garage_door.wallPanelEmulated)
        {
            // will reconnect in after tx complete + 5ms
            wallPanelConnected = WP_DISCONNECTED;
            digitalWrite(STATUS_DOOR_PIN, wallPanelConnected);
            // ESP_LOGD(TAG, "WP-");
            delay(2);
        }

        ESP_LOGD(TAG, "SEC1 TX 0x%02X (%s)", toSend, SEC1_CMD(toSend));
    }
    else if (!comms_status_done && !comms_status_start && toSend == secplus1Codes::QueryDoorStatus)
    {
        // First time we send a status poll command start timeout so we can tell if the GDO is responding to us.
        comms_status_start = _millis();
        ESP_LOGI(TAG, "Start GDO initialization timeout for %dms", COMMS_STATUS_TIMEOUT);
    }

    // aprox 10ms to write byte
    // every byte we send echos, but want the echo on polls to id the GDO response
    Sec1Serial.write(toSend);
    // timestamp tx
    last_tx = _millis();
    // byte sent
    success = true;

    // this to "confirm" tx byte
    // there is never any issues when sending without a wall panel
    // but all push/release commands need to be read in here(since enableRx is now enabled)
    if (!poll_cmd)
    {
        // read off echo, it is ready right after the write()
        byte echoByte;
        int count = Sec1Serial.readBytes(&echoByte, 1);
        // clear RxPending flag
        isRxPending();
        // check echo
        if (count == 0)
        {
            // LOST THE BYTE COMPLETELY
            ESP_LOGD(TAG, "SEC1 TX LOST ECHO OF: 0x%02X", toSend);
            // It may still arrive after the read timed out; comms_loop_sec1()
            // would then parse it as a wall-panel press (push count, door-key
            // motion). Remember it so the parser can drop it.
            sec1LateEchoByte = toSend;
            sec1LateEchoAtMs = (uint32_t)_millis();
            // success = false;
        }
        else
        {
            // did the received byte match the sent?
            if (echoByte != toSend)
            {
                ESP_LOGD(TAG, "SEC1 TX MISMATCH ECHO OF: tx:0x%02X rx:0x%02X", toSend, echoByte);
                success = false;
            }
            else
            {
                // GOOD ECHO
                ESP_LOGV(TAG, "SEC1 TX ECHO OF: 0x%02X", echoByte);
            }
        }
    }

    // re-enable rx
    if (!poll_cmd)
    {
        // TODO enable RX if disabled above
        // sw_serial.enableRx(true);

        if (!garage_door.wallPanelEmulated)
        {
            // reconnect after tx complete
            delay(2);
            wallPanelConnected = WP_CONNECTED;
            digitalWrite(STATUS_DOOR_PIN, wallPanelConnected);
            // ESP_LOGD(TAG, "WP+");
            // settle
            delay(2);
            // we just connected the panel, if some bits coming in (due to connection), clear RxPending flag & flush
            isRxPending();
            Sec1Serial.flush();
        }
    }

    return success;
}

/**************************** CONTROLLER CODE *******************************
 * SECURITY+2.0
 */
bool transmitSec2(PacketAction &pkt_ac)
{
    // inverted logic, so this pulls the bus low to assert it
    digitalWrite(UART_TX_PIN, HIGH);
    delayMicroseconds(1300);
    digitalWrite(UART_TX_PIN, LOW);
    delayMicroseconds(130);

    // check to see if anyone else is continuing to assert the bus after we have released it
    if (digitalRead(UART_RX_PIN))
    {
        ESP_LOGI(TAG, "Collision detected, waiting to send packet");
        return false;
    }

    if (!comms_status_done && !comms_status_start)
    {
        // First time we send a packet start a timeout so we can tell if the GDO is responding to us.
        comms_status_start = _millis();
        ESP_LOGI(TAG, "Start GDO initialization timeout for %dms", COMMS_STATUS_TIMEOUT);
    }

    uint8_t buf[SECPLUS2_CODE_LEN];
    if (pkt_ac.pkt.encode(rolling_code, buf) != 0)
    {
        ESP_LOGE(TAG, "Could not encode packet");
    }
    else
    {
        // Use LED to signal activity
        led.flash(FLASH_ACTIVITY_MS);
        sw_serial.write(buf, SECPLUS2_CODE_LEN);
        delayMicroseconds(100);
        // timestamp tx
        last_tx = _millis();
    }
    pkt_ac.pkt.print();

    if (pkt_ac.inc_counter)
    {
        rolling_code = (rolling_code + 1) & 0xfffffff;
    }

    return true;
}

bool process_PacketAction(PacketAction &pkt_ac)
{
    if (doorControlType == 2)
    {
        return transmitSec2(pkt_ac);
    }
    else if (pkt_ac.pkt.m_data.value.cmd)
    {
        return transmitSec1(pkt_ac.pkt.m_data.value.cmd);
    }
    return false;
}

// Sec+1.0 force-close sends a door-button press whose release is sent only
// when the hold timer expires. Every successful force-close cancels that timer
// (door reports Closing), so the press is left unreleased, and the opener then
// ignores the next press: it sees no new edge. Measured on .105 with debug
// logging: FC press 0x30, no release, then a stop (0x30 0x31 0x31) 4.9 s later
// was ignored and the door ran closed. The hold itself is left alone (it may be
// what carries a force-close past the sensors); instead the next door command
// releases it first. Set/cleared from esp_timer, HomeSpan and loopTask.
static volatile bool fcPressUnreleased = false;
static void request_force_close_clear(const char *reason);
static volatile bool forceCloseInProgress = false; // defined here: door_command() below reads it

static void release_unreleased_fc_press(const char *why)
{
    if (doorControlType != 1)
        return;
    if (!__atomic_exchange_n(&fcPressUnreleased, false, __ATOMIC_ACQ_REL))
        return;
    PacketData data;
    data.type = PacketDataType::DoorAction;
    data.value.door_action.action = DoorAction::Close;
    data.value.door_action.pressed = false;
    data.value.cmd = secplus1Codes::DoorButtonRelease;
    data.value.door_action.id = 1;
    Packet pkt = Packet(PacketCommand::DoorAction, data, id_code);
    PacketAction pkt_ac = {pkt, true, 0};
    if (!txQueuePush(&pkt_ac))
    {
        ESP_LOGE(TAG, "FORCE CLOSE: tx queue full releasing held press (%s)", why);
        __atomic_store_n(&fcPressUnreleased, true, __ATOMIC_RELEASE); // try again on the next command
        return;
    }
    ESP_LOGI(TAG, "FORCE CLOSE: released held press (%s)", why);
}

// ---- Force-close retry (Sec+1.0) -------------------------------------------
// With the photo-eye blinded (sun), the opener sometimes backs out of a
// force-close part-way and runs the door open again. Measured 2026-12-11:
// the firmware sent byte-identical sequences in closes that finished and in
// closes that reversed. When a close that a force-close started reverses and
// nobody asked for it, run force-close ONCE more as soon as the door is open.
//
//   request (HomeKit / web forceClose / auto-close) -> sequence starts:
//       budget=1, pending=0, startedAt=now
//   door enters Closing within the start window    -> closingByFc=1
//   Closing -> Opening (or -> Open), closingByFc, budget=1
//                                                  -> pending=1, budget=0
//   door reports Open, pending=1, not expired      -> fire force-close (budget stays 0)
//   any user door request (open/close/toggle, HomeKit Open, web door key)
//                                                  -> cancel: everything 0
//   door reports Stopped or Closed                 -> everything 0
//   the retry close reverses too                   -> budget=0, so nothing: door stays open
//
// The retry does not send a release for the press the first close left held.
// Today three force-closes that followed an untouched reversal started on
// their first press with that press still unreleased, and if the opener does
// ignore press 1 the normal release/gap/press 2 of the sequence recovers.
//
// The firmware cannot tell the sun from a real obstacle or a remote/wall
// button press: all three look the same. The owner chose a single retry for
// every force-close, including the auto-close timer (2026-12-11).
// consume() runs on the task that processes GDO status; cancel() and the
// sequence start run on HomeSpan/web/esp_timer tasks, so each flag is one
// atomically written word and a lost race costs at most one retry.
static volatile bool fcRetryBudget = false;
static volatile bool fcRetryPending = false;
static volatile bool fcRetryInternal = false; // the retry itself is calling door_command_force_close()
static volatile uint32_t fcSeqStartedAtMs = 0; // 0 = no recent sequence start
static volatile uint32_t fcRetryArmedAtMs = 0;
static volatile uint32_t fcRetryHoldMs = 3500;
// The sequence in flight is a single press meant to stop an opening door.
// Written at sequence start (owner of the in-progress flag), read by the
// release callback on the esp_timer task.
static volatile bool fcStopOnly = false;
// Set when a stop-only press completes: the clear that follows does not
// start the re-entry cooldown, so the next tap can close the stopped door
// at once. The cooldown guards a door that has just started closing; here
// the door is standing still.
static volatile bool fcNoCooldownOnce = false;

// Open intent (Sec+1.0). An Open request cannot always produce an opening
// door: a force-close press the opener has already accepted still starts the
// close after the Open cancelled the hold, and a press on a door stopped
// part-way can send it down instead of up (both seen on the door with .108,
// 2026-12-11 14:15:37 and 14:16:12). A press on a closing door reverses it,
// so when an Open is followed within a few seconds by Closing, one press is
// sent to turn the door round. One shot; any close or toggle request clears
// it, so it never fights a close that was asked for.
// Holds the request time from now_ms_nz() (0 = none).
static volatile uint32_t openIntentAtMs = 0;
static constexpr uint32_t OPEN_INTENT_WINDOW_MS = 6000;

static void open_intent_set()
{
    if (doorControlType == 1)
        __atomic_store_n(&openIntentAtMs, now_ms_nz(), __ATOMIC_RELEASE);
}

static void open_intent_clear()
{
    __atomic_store_n(&openIntentAtMs, 0u, __ATOMIC_RELEASE);
}

// Called from update_door_state (loopTask) with the state just reported.
static void open_intent_consume(GarageDoorCurrentState current_state)
{
    const uint32_t at = __atomic_load_n(&openIntentAtMs, __ATOMIC_ACQUIRE);
    if (at == 0)
        return;
    if ((uint32_t)(now_ms_nz() - at) >= OPEN_INTENT_WINDOW_MS ||
        current_state == GarageDoorCurrentState::CURR_OPENING)
    {
        // Too late to be a consequence of that request, or the door is opening.
        open_intent_clear();
        return;
    }
    if (current_state != GarageDoorCurrentState::CURR_CLOSING)
        return;
    if (__atomic_exchange_n(&openIntentAtMs, 0u, __ATOMIC_ACQ_REL) == 0)
        return; // cleared by a close request in the meantime
    ESP_LOGI(TAG, "Door started closing right after an open request; reversing it");
    if (!door_command(DoorAction::Stop))
        ESP_LOGW(TAG, "Reverse press was not sent");
}
static constexpr uint32_t FC_RETRY_START_MARGIN_MS = 10000; // after both holds, for the door to report Closing
static constexpr uint32_t FC_RETRY_OPEN_MARGIN_MS = 10000;  // on top of the measured open duration
static constexpr uint32_t FC_RETRY_MIN_WAIT_MS = 3200;      // > FORCE_CLOSE_REENTRY_COOLDOWN_MS (3000)

void force_close_retry_cancel(const char *why)
{
    __atomic_store_n(&fcRetryBudget, false, __ATOMIC_RELEASE);
    __atomic_store_n(&fcSeqStartedAtMs, 0u, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&fcRetryPending, false, __ATOMIC_ACQ_REL))
        ESP_LOGI(TAG, "FORCE CLOSE: retry cancelled (%s)", why);
}

// Called by door_command_force_close() once it owns the sequence.
static void force_close_retry_on_sequence_start(uint32_t hold_ms)
{
    if (!__atomic_load_n(&fcRetryInternal, __ATOMIC_ACQUIRE))
    {
        // A fresh request replaces whatever was pending and gets one retry.
        __atomic_store_n(&fcRetryPending, false, __ATOMIC_RELEASE);
        __atomic_store_n(&fcRetryBudget, true, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&fcRetryHoldMs, hold_ms, __ATOMIC_RELEASE);
    uint32_t now = (uint32_t)_millis();
    __atomic_store_n(&fcSeqStartedAtMs, now ? now : 1u, __ATOMIC_RELEASE);
}

static void force_close_retry_consume(GarageDoorCurrentState current_state)
{
    static GarageDoorCurrentState prev = (GarageDoorCurrentState)0xFF;
    static bool closingByFc = false; // this task only
    const GarageDoorCurrentState was = prev;
    prev = current_state;
    if (doorControlType != 1)
        return;

    const uint32_t now = (uint32_t)_millis();
    switch (current_state)
    {
    case GarageDoorCurrentState::CURR_CLOSING:
        if (was != GarageDoorCurrentState::CURR_CLOSING)
        {
            // Did a force-close start this close? Only if a sequence began
            // recently enough for this to be its door movement.
            const uint32_t started = __atomic_exchange_n(&fcSeqStartedAtMs, 0u, __ATOMIC_ACQ_REL);
            const uint32_t window = 2u * __atomic_load_n(&fcRetryHoldMs, __ATOMIC_ACQUIRE) + FC_RETRY_START_MARGIN_MS;
            closingByFc = (started != 0) && ((uint32_t)(now - started) <= window);
        }
        return;

    case GarageDoorCurrentState::CURR_OPENING:
    case GarageDoorCurrentState::CURR_OPEN:
        if (was == GarageDoorCurrentState::CURR_CLOSING)
        {
            const bool byFc = closingByFc;
            closingByFc = false;
            if (byFc && __atomic_exchange_n(&fcRetryBudget, false, __ATOMIC_ACQ_REL))
            {
                __atomic_store_n(&fcRetryArmedAtMs, now, __ATOMIC_RELEASE);
                __atomic_store_n(&fcRetryPending, true, __ATOMIC_RELEASE);
                ESP_LOGI(TAG, "FORCE CLOSE: door reversed without a request; will retry once when it is open");
            }
        }
        if (current_state != GarageDoorCurrentState::CURR_OPEN)
            return;
        if (!__atomic_load_n(&fcRetryPending, __ATOMIC_ACQUIRE))
            return;
        {
            const uint32_t openMs = (garage_door.openDuration > 0) ? (uint32_t)garage_door.openDuration * 1000u : 20000u;
            const uint32_t waited = (uint32_t)(now - __atomic_load_n(&fcRetryArmedAtMs, __ATOMIC_ACQUIRE));
            if (waited < FC_RETRY_MIN_WAIT_MS)
            {
                // door_command_force_close() refuses for 3 s after the last
                // sequence was cleared (at Closing). Leave the retry pending and
                // look again on the next status poll instead of losing it.
                return;
            }
            // Take it now; a cancel that got in first wins.
            if (!__atomic_exchange_n(&fcRetryPending, false, __ATOMIC_ACQ_REL))
                return;
            if (waited > openMs + FC_RETRY_OPEN_MARGIN_MS)
            {
                ESP_LOGI(TAG, "FORCE CLOSE: retry dropped, door took %lums to report open", (unsigned long)waited);
                return;
            }
            ESP_LOGI(TAG, "FORCE CLOSE: retrying once after unrequested reversal (door open after %lums)", (unsigned long)waited);
            __atomic_store_n(&fcRetryInternal, true, __ATOMIC_RELEASE);
            door_command_force_close(__atomic_load_n(&fcRetryHoldMs, __ATOMIC_ACQUIRE));
            __atomic_store_n(&fcRetryInternal, false, __ATOMIC_RELEASE);
        }
        return;

    default: // Stopped, Closed, unknown: the close ended some other way
        closingByFc = false;
        if (was == current_state)
            return;
        __atomic_store_n(&fcRetryBudget, false, __ATOMIC_RELEASE);
        if (__atomic_exchange_n(&fcRetryPending, false, __ATOMIC_ACQ_REL))
            ESP_LOGI(TAG, "FORCE CLOSE: retry dropped, door is %s", DOOR_STATE(current_state));
        return;
    }
}

bool force_close_in_progress()
{
    return __atomic_load_n(&forceCloseInProgress, __ATOMIC_ACQUIRE);
}

bool door_command(DoorAction action)
{
    // Sec+1.0: for the first ~15 s after boot we listen for a real digital
    // wall panel, and any reply from the opener is taken as proof that one
    // exists. A command sent in that window makes the opener reply, so the
    // unit decided a panel was present, never started emulating one, and
    // stayed deaf until rebooted (twice on 2026-12-11). Refuse until then.
    if (doorControlType == 1 && !wallPanelDetected && !garage_door.wallPanelEmulated)
    {
        ESP_LOGW(TAG, "Door command ignored: still starting up (looking for a wall panel)");
        return false;
    }
    if (doorControlType != 3)
    {
        // upstream d99b8df (issue 177), adapted: debounce door commands.
        // Upstream clears its flag on every status poll (~1 s on Sec+1.0),
        // which is shorter than the door takes to start moving; ours clears
        // on a real state change or after DOOR_CMD_DEBOUNCE_MS.
        // Not applied to dry contact (doorControlType 3), as upstream.
        // Sec+1.0 force-close never comes through here (direct txQueuePush),
        // so this cannot swallow a force-close attempt or retry.
        uint32_t prev = __atomic_load_n(&doorCmdPendingAtMs, __ATOMIC_ACQUIRE);
        const uint32_t nowMs = now_ms_nz();
        bool drop = false;
        if (prev != 0 && (uint32_t)(nowMs - prev) < DOOR_CMD_DEBOUNCE_MS)
        {
            drop = true;
        }
        else
        {
            // Claim the slot. If the claim fails because a state-change clear
            // (0) or an expiry landed between the load and the CAS, retry once;
            // otherwise a concurrent caller on another task won the claim, and
            // two simultaneous door commands are exactly the duplicate case.
            bool claimed = claim_word(&doorCmdPendingAtMs, &prev, nowMs);
            if (!claimed && (prev == 0 || (uint32_t)(nowMs - prev) >= DOOR_CMD_DEBOUNCE_MS))
                claimed = claim_word(&doorCmdPendingAtMs, &prev, nowMs);
            if (!claimed)
                drop = true;
        }
        if (drop)
        {
            // Rate-limited: log the first drop, then one summary per 5 s window.
            static uint32_t lastDoorDebounceLogMs = 0;
            static uint32_t doorDebounceSuppressed = 0;
            uint32_t ageMs = (uint32_t)(nowMs - prev);
            if (ageMs > DOOR_CMD_DEBOUNCE_MS)
                ageMs = 0; // lost the claim to a stamp newer than nowMs
            const uint32_t sinceLogMs = (lastDoorDebounceLogMs == 0) ? UINT32_MAX : (uint32_t)(nowMs - lastDoorDebounceLogMs);
            const char *actionName = (action == DoorAction::Open) ? "Open" : (action == DoorAction::Close) ? "Close"
                                                                         : (action == DoorAction::Stop)    ? "Stop"
                                                                                                           : "Toggle";
            if (sinceLogMs > 5000UL)
            {
                if (doorDebounceSuppressed > 0)
                {
                    ESP_LOGW(TAG, "DOOR DEBOUNCE: dropped %s command, previous door command %ums ago and no state change yet [+%u suppressed in last %ums]",
                             actionName, (unsigned)ageMs, (unsigned)doorDebounceSuppressed, (unsigned)sinceLogMs);
                }
                else
                {
                    ESP_LOGW(TAG, "DOOR DEBOUNCE: dropped %s command, previous door command %ums ago and no state change yet",
                             actionName, (unsigned)ageMs);
                }
                lastDoorDebounceLogMs = nowMs;
                doorDebounceSuppressed = 0;
            }
            else
            {
                doorDebounceSuppressed++;
            }
            // Make the web UI re-read the real state (it may have gone optimistic).
            last_reported_garage_door.current_state = (GarageDoorCurrentState)0xFF;
            return false;
        }

        // A force-close press may still be held (see fcPressUnreleased).
        // Release it first or the opener ignores the press below. Only for
        // Open and Stop: those are the user taking the door back. Close and
        // Toggle (which is how a close is sent on this path) must not end a
        // force-close hold early.
        if (action == DoorAction::Open || action == DoorAction::Stop)
        {
            // Also end the sequence, so a pending second attempt cannot press
            // on top of this command (hold-expiry callback window, gap window).
            if (__atomic_load_n(&forceCloseInProgress, __ATOMIC_ACQUIRE))
                request_force_close_clear("open/stop command during force-close");
            release_unreleased_fc_press("before open/stop command");
        }

        // SECURITY1.0/2.0 commands
        PacketData data;
        data.type = PacketDataType::DoorAction;
        data.value.door_action.action = action;
        data.value.door_action.pressed = true;
        if (doorControlType == 1)
            data.value.cmd = secplus1Codes::DoorButtonPress;
        data.value.door_action.id = 1;

        Packet pkt = Packet(PacketCommand::DoorAction, data, id_code);
        PacketAction pkt_ac = {pkt, false, 0};
        if (!txQueuePush(&pkt_ac))
        {
            ESP_LOGE(TAG, "packet queue full, dropping door command pressed pkt");
            // Nothing went out: release the debounce so the user's retry is not blocked.
            // (If a later release push fails we keep it: a press already went out.)
            __atomic_store_n(&doorCmdPendingAtMs, 0u, __ATOMIC_RELEASE);
            return false;
        }

        /* Removing this section as testing with 398LM (a 0x37 wall panel) was never successful.
        if (is_0x37_panel && (garage_door.current_state == GarageDoorCurrentState::CURR_CLOSED ||
                              garage_door.current_state == GarageDoorCurrentState::CURR_OPEN ||
                              garage_door.current_state == GarageDoorCurrentState::CURR_STOPPED))
        {
            // Anticipate that the door is about to start moving
            door_moving = true;
        }
        */

        // do button release
        pkt_ac.pkt.m_data.value.door_action.pressed = false;
        if (doorControlType == 1)
            pkt_ac.pkt.m_data.value.cmd = secplus1Codes::DoorButtonRelease;
        pkt_ac.inc_counter = true;
        if (!txQueuePush(&pkt_ac))
        {
            ESP_LOGE(TAG, "packet queue full, dropping door command release pkt");
            return false;
        }

        // if sec+1.0, repeat the release
        if (doorControlType == 1)
        {
            if (!txQueuePush(&pkt_ac))
            {
                ESP_LOGE(TAG, "packet queue full, dropping door command release pkt");
                return false;
            }
        }
        send_get_status();
    }
    else
    {
        // Dry contact commands (only toggle functionality, open/close/toggle/stop -> toggle)
        // Toggle signal
        digitalWrite(UART_TX_PIN, HIGH);
        delay(500);
        digitalWrite(UART_TX_PIN, LOW);
    }
    return true;
}

// ---- Force-close (wall-button hold-to-close emulation) ----
// One /setgdo POST = full hold-to-close override sequence. The GDO motor's
// override gate requires TWO sequential press-hold cycles — the first emits
// the UL-mandated TTC warning, the second confirms intent and engages the
// override past a tripped photo-eye. This is exactly what holding a real
// wall button + retrying does:
//
//   Press 1 → 3500ms hold (with TTC light-flash warning) → Release 1
//   Wait 1500ms idle (no comms-stream noise during gap)
//   Press 2 → 3500ms hold (with TTC light-flash warning) → Release 2
//
// Field tested timing: 5000ms total from press-1-start to press-2-start
// engages the override. Anything shorter overlaps the two presses inside
// press-1's hold, which the motor reads as a single noisy press and
// ignores. The 1500ms gap (= 5000ms total - 3500ms hold) is the magic.
//
// If the door starts closing after press 1 alone (not blocked by photo
// eye), the second cycle is skipped automatically — no double-trigger.
//
// Only meaningful on Sec+1.0. Verified 2026-05-06 against
// lib/ratgdo/Packet.h: the Sec+2.0 DoorAction packet
// (PacketCommand::DoorAction = 0x280) carries only a 1-bit `pressed`
// field (DoorActionCommandData, Packet.h:125) — there is no
// held/hold-override/photo-eye-skip variant. No other PacketCommand
// in the Sec+2.0 wireline command set encodes a force-close override
// either. A wired Sec+2.0 wall panel asserting hold-to-close talks to
// the GDO over the same one-wire bus we share, but the held semantics
// live in physical button-down duration, not in a distinguishable
// packet type we could re-emit. The two-press/hold sequence above
// therefore degrades to a single normal-close request on Sec+2.0,
// which the motor will refuse if the photo eye is tripped — same as
// any non-held wall-button tap.
static volatile int forceCloseAttempt = 0;
static volatile uint32_t forceCloseHoldMsCached = 3500;
// HK-FC press-mechanic cache. false = legacy 2-attempt sequence
// (press → release → 1.5s gap → press → release). true = single
// continuous hold for forceCloseHoldMsCached ms (mimics a human
// holding the wall button). Updated via comms_refresh_force_close_single_hold
// from helperForceCloseSingleHold (settings save) and at boot in setup_comms.
static volatile bool forceCloseSingleHoldCached = false;
// forceCloseInProgress is defined above door_command() (used there).
// log-audit-20260515-009: reentry cooldown — timestamp (set by
// clear_force_close_state BEFORE the inProgress atomic_clear) gates a second
// FC sequence from firing inside the cross-task race window where the
// HomeSpan task (loopTask) has not yet seen the post-FC current_state
// propagate. Strictly additive to the existing CURR_CLOSED/CLOSING/0xFF
// safety gate in door_command_force_close — does not relax it. Self-expires
// after FORCE_CLOSE_REENTRY_COOLDOWN_MS so a legitimate retry minutes later
// passes cleanly. Auto-close TTC fire path passes trivially (TTC schedule
// is minutes-scale, never seconds). On ESP8266 (uint32 _millis_t), wrap
// between store and load produces a huge uint32 delta → gate passes
// (fail-OPEN, never blocks a legitimate force-close).
static volatile _millis_t forceCloseClearedAtMs = 0;
static constexpr uint32_t FORCE_CLOSE_REENTRY_COOLDOWN_MS = 3000;
// Deferred gap-timer arm (Ticker → loopTask). 0 = no pending arm;
// non-zero = arm forceCloseGapTimer for that ms. force_close_drain_pending_arm
// re-checks forceCloseInProgress before arming so a concurrent
// clear_force_close_state can drop the request safely.
static volatile uint32_t forceCloseGapPendingArmMs = 0;
constexpr uint32_t FORCE_CLOSE_GAP_MS = 1500;
static void send_force_close_press();

// Centralized cleanup for in-flight force-close state. Called from:
//   - update_door_state(CURR_CLOSING) when TTCtimer.detach() kills the
//     pending release callback. This is the primary leak path: every
//     successful force-close transitions Open → Closing partway through
//     the press hold, the state machine cancels TTCtimer, and the
//     release callback that would normally clear forceCloseInProgress
//     never fires.
//   - update_door_state(CURR_OPEN/CURR_CLOSED/CURR_STOPPED) defensively,
//     so any unanticipated abort path can't permanently poison the flag.
//
// Safe to call when no force-close is in flight — early-returns silently.
// `reason` is logged for diagnostics so we can tell which path triggered
// the cleanup if it ever fires unexpectedly.
// loopTask-only — direct callers must run on loopTask. Ticker / esp_timer
// callers go through request_force_close_clear() to avoid racing the
// gap-timer drain on the same Ticker (audit findings A + G).
static void clear_force_close_state(const char *reason)
{
    if (!__atomic_load_n(&forceCloseInProgress, __ATOMIC_ACQUIRE)) return;
    ESP_LOGD(TAG, "FORCE CLOSE: clearing in-progress flag (%s)", reason);
    forceCloseAttempt = 0;
    // detach forceCloseGapTimer: clearing in-flight force-close state — kill any
    // pending gap-timer arm that would have fired the second press. Internal to
    // the force-close module; loopTask-only.
    forceCloseGapTimer.detach();
    // v38 (audit W2): release-store. Pairs with the acquire-load in
    // force_close_drain_pending_arm. Fourth flag from the V3-pattern
    // family that was missed in the v32/v36 atomic discipline pass.
    __atomic_store_n(&forceCloseGapPendingArmMs, (uint32_t)0, __ATOMIC_RELEASE);
    // log-audit-20260515-009: stamp the cleared-at timestamp BEFORE the
    // inProgress atomic_clear. Ordering matters — the reentry cooldown
    // check in door_command_force_close reads forceCloseClearedAtMs via
    // acquire-load and uses it to gate a possibly-concurrent second FC
    // request. Releasing the timestamp first guarantees any task that
    // sees inProgress=false will also see the fresh timestamp.
    {
        const bool noCooldown = __atomic_exchange_n(&fcNoCooldownOnce, false, __ATOMIC_ACQ_REL);
        __atomic_store_n(&forceCloseClearedAtMs, noCooldown ? (_millis_t)0 : _millis(), __ATOMIC_RELEASE);
    }
    __atomic_clear(&forceCloseInProgress, __ATOMIC_RELEASE);
}

// Deferred clear request. Set by Ticker / esp_timer callers; drained on
// loopTask via force_close_drain_pending_clear(). Reason pointer must
// be a string literal (.rodata) — a single 32-bit pointer write is
// atomic on Xtensa, so the reason is never observed torn.
static volatile bool        forceCloseClearPending = false;
static const char * volatile forceCloseClearReason = nullptr;

static void request_force_close_clear(const char *reason)
{
    forceCloseClearReason = reason;
    __atomic_store_n(&forceCloseClearPending, true, __ATOMIC_RELEASE);
}

// Drain the deferred gap-timer arm request. Re-checks forceCloseInProgress
// AFTER the request was set — if clear_force_close_state ran in the
// meantime (door went CLOSING), the request is silently dropped.
void force_close_drain_pending_arm()
{
    if (__atomic_load_n(&forceCloseGapPendingArmMs, __ATOMIC_ACQUIRE) == 0) return;
    // v38 (audit W2): drain consume side. The acquire-load above already
    // ordered all earlier writes by the producer; the relaxed read of
    // armMs here is fine because the same task does both. The relaxed
    // store-back-to-zero races nothing — only the producer (esp_timer)
    // and this drain (loopTask) touch the flag, and the producer always
    // writes a non-zero value.
    uint32_t armMs = __atomic_load_n(&forceCloseGapPendingArmMs, __ATOMIC_RELAXED);
    __atomic_store_n(&forceCloseGapPendingArmMs, (uint32_t)0, __ATOMIC_RELAXED);
    if (!__atomic_load_n(&forceCloseInProgress, __ATOMIC_ACQUIRE))
    {
        ESP_LOGD(TAG, "FORCE CLOSE: gap-arm request dropped (sequence already cleared)");
        return;
    }
    // detach forceCloseGapTimer: drain-arm path — clobber any prior gap-timer
    // before re-arming with the requested ms. Internal force-close
    // bookkeeping; loopTask-only.
    forceCloseGapTimer.detach();
    forceCloseGapTimer.once_ms(armMs, send_force_close_press);
}

// Drain the deferred clear request from loopTask. Closes audit findings
// A + G — esp_timer-task clear_force_close_state callers (TTCtimer
// callbacks) racing the loopTask gap-timer drain on the same Ticker.
void force_close_drain_pending_clear()
{
    if (!__atomic_load_n(&forceCloseClearPending, __ATOMIC_ACQUIRE)) return;
    const char *reason = forceCloseClearReason;
    __atomic_store_n(&forceCloseClearPending, false, __ATOMIC_RELEASE);
    clear_force_close_state(reason ? reason : "deferred (no reason)");
}

static void send_force_close_release_then_maybe_retry()
{
    // log-audit-20260513-007: re-check forceCloseInProgress at callback entry.
    // clear_force_close_state may have run on the loopTask drain (door=Closing
    // observed during our hold) between delayFnCall scheduling and this
    // callback firing — that path zeroes forceCloseAttempt + inProgress.
    // We MUST still send the release packet (pairs with the press; skipping
    // it would leave the GDO observing an indefinite wall-button hold), but
    // the downstream "attempt N/2" log and attempt-2 scheduling must be
    // suppressed — otherwise we get a phantom "attempt 0/2" log line and an
    // attempt-2 arm that the drain drops anyway.
    const bool stillInProgress = __atomic_load_n(&forceCloseInProgress, __ATOMIC_ACQUIRE);

    PacketData data;
    data.type = PacketDataType::DoorAction;
    data.value.door_action.action = DoorAction::Close;
    data.value.door_action.pressed = false;
    data.value.cmd = secplus1Codes::DoorButtonRelease;
    data.value.door_action.id = 1;

    Packet pkt = Packet(PacketCommand::DoorAction, data, id_code);
    PacketAction pkt_ac = {pkt, true, 0};
    if (!txQueuePush(&pkt_ac))
    {
        ESP_LOGE(TAG, "FORCE CLOSE: tx queue full on release");
        if (stillInProgress) request_force_close_clear("tx queue full on release");
        return;
    }
    __atomic_store_n(&fcPressUnreleased, false, __ATOMIC_RELEASE);
    // Sec+1.0 normally sends release twice for reliability — preserve that here too.
    if (!txQueuePush(&pkt_ac))
    {
        ESP_LOGE(TAG, "FORCE CLOSE: tx queue full on release retry");
    }
    send_get_status();

    if (!stillInProgress)
    {
        ESP_LOGI(TAG, "FORCE CLOSE: release sent, sequence already cleared (door began Closing during hold)");
        return;
    }

    if (forceCloseSingleHoldCached)
    {
        ESP_LOGI(TAG, "FORCE CLOSE: release sent (single-hold mechanic)");
    }
    else
    {
        ESP_LOGI(TAG, "FORCE CLOSE: release sent (2-attempt mechanic, attempt %d/2)", forceCloseAttempt);
    }

    // If the first press alone got the door moving toward Closed, override
    // wasn't needed (photo-eye wasn't actually blocking). Skip second press
    // to avoid toggling the now-closing door back to Open.
    // (Applies to 2-attempt only — single-hold has no second press.)
    if (forceCloseAttempt >= 1 &&
        (garage_door.current_state == GarageDoorCurrentState::CURR_CLOSING ||
         garage_door.current_state == GarageDoorCurrentState::CURR_CLOSED))
    {
        ESP_LOGI(TAG, "FORCE CLOSE: door already closing/closed — sequence complete");
        request_force_close_clear("door already closing/closed after attempt 1");
        return;
    }

    // Stop-only (close request on an opening door): press 1 has stopped the
    // door; do not go on to press 2, which would close it.
    if (__atomic_exchange_n(&fcStopOnly, false, __ATOMIC_ACQ_REL))
    {
        ESP_LOGI(TAG, "FORCE CLOSE: stop-only press released; door left as it is");
        __atomic_store_n(&fcNoCooldownOnce, true, __ATOMIC_RELEASE);
        request_force_close_clear("stop-only press complete");
        return;
    }

    // HK-FC press-mechanic gate. Single-hold mode terminates after the
    // first press's release — the GDO has already seen one continuous
    // button-down for forceCloseHoldMsCached, which on Sec+1.0 is the
    // human-wall-button-equivalent override pattern. The 2-attempt
    // sequence below is reserved for the legacy mechanic.
    if (forceCloseSingleHoldCached)
    {
        ESP_LOGI(TAG, "FORCE CLOSE: single-hold sequence complete");
        request_force_close_clear("single-hold mode complete");
        return;
    }

    if (forceCloseAttempt < 2)
    {
        ESP_LOGI(TAG, "FORCE CLOSE: scheduling attempt %d/2 after %lums idle gap", forceCloseAttempt + 1, FORCE_CLOSE_GAP_MS);
        // v38 (audit W2): release-store from esp_timer-task producer
        // (this function runs via TTCtimer/delayFnCall). Pairs with
        // acquire-load in force_close_drain_pending_arm on loopTask.
        __atomic_store_n(&forceCloseGapPendingArmMs, (uint32_t)FORCE_CLOSE_GAP_MS, __ATOMIC_RELEASE);
    }
    else
    {
        ESP_LOGI(TAG, "FORCE CLOSE: 2-attempt sequence complete");
        request_force_close_clear("2-attempt sequence complete");
    }
}

static void send_force_close_press()
{
    forceCloseAttempt++;
    if (forceCloseSingleHoldCached)
    {
        ESP_LOGI(TAG, "FORCE CLOSE: press fired, holding for %lums (single-hold mechanic)", forceCloseHoldMsCached);
    }
    else
    {
        ESP_LOGI(TAG, "FORCE CLOSE: press fired, attempt %d/2 holding for %lums", forceCloseAttempt, forceCloseHoldMsCached);
    }

    PacketData data;
    data.type = PacketDataType::DoorAction;
    data.value.door_action.action = DoorAction::Close;
    data.value.door_action.pressed = true;
    data.value.cmd = secplus1Codes::DoorButtonPress;
    data.value.door_action.id = 1;

    Packet pkt = Packet(PacketCommand::DoorAction, data, id_code);
    PacketAction pkt_ac = {pkt, false, 0};
    if (!txQueuePush(&pkt_ac))
    {
        ESP_LOGE(TAG, "FORCE CLOSE: tx queue full on press");
        request_force_close_clear("tx queue full on press");
        return;
    }
    __atomic_store_n(&fcPressUnreleased, true, __ATOMIC_RELEASE);

    // Schedule release via delayFnCall — which also runs the TTC warning
    // sequence (light-press flashes during the delay). The TTC warning is
    // UL-mandated and the motor's override gate requires it.
    //
    // preempt_force_close=false: this call IS scheduling the force-close press
    // release; we MUST NOT clear force-close state here (would tear down the
    // 2-attempt sequence by resetting forceCloseAttempt before the release
    // callback fires). Only external callers of delayFnCall preempt
    // force-close.
    delayFnCall(forceCloseHoldMsCached, send_force_close_release_then_maybe_retry, /*preempt_force_close=*/false);
}

// HK-FC (fork addition): refresh the cached force-close press-hold
// duration after a /setgdo settings save. The cache is also written
// directly by door_command_force_close itself (after clamping the
// caller-supplied hold_ms).
//
// Picks the active hold-ms field based on the SingleHold mechanic flag:
//   2-attempt mechanic → cfg_forceCloseHoldMs       (default 3500, max 10000)
//   single-hold mode   → cfg_forceCloseHoldMsSingle (default 7000, max 15000)
// Both fields persist independently so flipping the checkbox doesn't
// destroy either timing. Clamp range is the union (1000-15000) so the
// cache can hold either field's max value.
//
// RELAXED store is fine: the only racing reader is door_command_force_close,
// which immediately overwrites the cache after its own clamp pass — there
// is no stale-observer window with safety implications.
//
// ESP32-only body: getForceCloseHoldMs() / getForceCloseHoldMsSingle() are
// only declared on the ESP32 path of userSettings (config.h #ifndef ESP8266
// block). The ESP8266 build short-circuits to a no-op so the link symbol
// still exists.
void comms_refresh_force_close_hold_ms()
{
#ifndef ESP8266
    const bool single = userConfig->getForceCloseSingleHold();
    uint32_t hold = single ? userConfig->getForceCloseHoldMsSingle()
                           : userConfig->getForceCloseHoldMs();
    const uint32_t fallback = single ? 7000u : 3500u;
    if (hold < 1000)  hold = fallback;
    if (hold > 15000) hold = 15000;
    __atomic_store_n(&forceCloseHoldMsCached, hold, __ATOMIC_RELAXED);
    ESP_LOGD(TAG, "FORCE CLOSE: cached hold-ms refreshed to %lums (%s mechanic)",
             (unsigned long)hold, single ? "single-hold" : "2-attempt");
#endif
}

// HK-FC: refresh the press-mechanic cache. Same RELAXED-store rationale
// as comms_refresh_force_close_hold_ms — single-byte volatile bool, only
// racing reader is send_force_close_release_then_maybe_retry which reads
// once per release callback. Worst case observation: a single press
// runs under the prior mechanic before the cache flip is visible. No
// safety implications either way.
//
// Also chains to comms_refresh_force_close_hold_ms because the active
// hold-ms field depends on this flag — flipping the mechanic must
// re-pick which user-saved duration is loaded into the cache.
void comms_refresh_force_close_single_hold()
{
#ifndef ESP8266
    bool single = userConfig->getForceCloseSingleHold();
    __atomic_store_n(&forceCloseSingleHoldCached, single, __ATOMIC_RELAXED);
    ESP_LOGD(TAG, "FORCE CLOSE: cached single-hold mode refreshed to %s",
             single ? "true (single press)" : "false (2-attempt)");
    // Mechanic flip → re-pick which hold-ms field feeds the cache.
    comms_refresh_force_close_hold_ms();
#endif
}

void door_command_force_close(uint32_t hold_ms)
{
    // A force-close request cancels any pending reverse-on-stop follow-up,
    // before any of the gates below, so the follow-up can never fire into or
    // after this sequence. No-op (word is 0) unless reverse-on-stop is enabled.
    __atomic_store_n(&stopFollowUp, 0u, __ATOMIC_RELEASE);
    // Likewise a close request ends any open intent (see open_intent_consume).
    open_intent_clear();

    if (doorControlType != 1)
    {
        ESP_LOGW(TAG, "FORCE CLOSE: Sec+2.0 protocol has no force-close-override packet (DoorAction carries press/release only); falling back to normal close (doorControlType=%lu) — photo-eye obstruction will still block", doorControlType);
        door_command(DoorAction::Close);
        return;
    }

    // SAFETY GATE: refuse to fire when the door is already in a closed or
    // closing state. The Sec+1.0 wall-button-press packet that drives
    // force-close is a TOGGLE on the GDO side: pressing while the door
    // is Closed makes the door OPEN; pressing while it's Closing stops it
    // mid-cycle. Neither is what the caller intends when they ask for
    // "close." A redundant close on an already-closed door must be a no-op.
    //
    // Triggered by 2026-05-07T22:31:03 incident: iOS HomeKit hub wrote
    // TargetDoorState=Closed to an already-closed door in HK-FC mode 2.
    // Pre-this-fix: force-close fired → press 1 toggled door OPEN →
    // attempt 2 stopped it half-open. Door sat half-open until iOS
    // re-triggered close 41 sec later. Half-open garage at night.
    //
    // CURR_OPEN, CURR_OPENING, CURR_STOPPED → fire (real force-close intent).
    // CURR_CLOSED, CURR_CLOSING                → no-op (already there or heading there).
    // Unknown / pre-init (0xFF)                → no-op for safety (can't reason).
    //
    // Protects ALL force-close call sites: HK-FC mode 2 primary tile,
    // HK-FC companion tile close, /setgdo forceClose=ms POST endpoint,
    // and the auto-close TTC fire path. close_door() has equivalent
    // gating in its own legacy implementation.
    bool stopOnly = false;
    {
        const GarageDoorCurrentState s = garage_door.current_state;
        if (s == GarageDoorCurrentState::CURR_CLOSED ||
            s == GarageDoorCurrentState::CURR_CLOSING ||
            (uint8_t)s == 0xFF)
        {
            ESP_LOGW(TAG, "FORCE CLOSE: refusing — door is already %s, no action taken (close request on a non-open door is a no-op)",
                     DOOR_STATE(s));
            return;
        }
        // A close request on a door that is still opening only stops it.
        // Before this the sequence ran in full: press 1 stopped the door and
        // press 2 closed it five seconds later, so a tap meant as "stop"
        // (the Home tile can only send Open or Closed) closed the door
        // (2026-12-11 13:02:01 and 13:09:42). The same held press 1 is still
        // sent, since that is what has stopped the opening door every time;
        // only press 2 is dropped. The door stays stopped and the next close
        // request starts a normal force-close from Stopped.
        stopOnly = (s == GarageDoorCurrentState::CURR_OPENING);
        // A close request while the stop-only press is still held on a door
        // it has already stopped: let the sequence run on to its second
        // press, which closes the door (the full sequence closed a stopped
        // door every time before .108). Without this the request was refused
        // as "already in progress" for the rest of the hold.
        // Not in single-hold mode, which has no second press: there the
        // request is refused below as already in progress. The exchange and
        // the one in the release callback let exactly one side win.
        if (s == GarageDoorCurrentState::CURR_STOPPED &&
            !forceCloseSingleHoldCached &&
            __atomic_load_n(&forceCloseInProgress, __ATOMIC_ACQUIRE) &&
            __atomic_exchange_n(&fcStopOnly, false, __ATOMIC_ACQ_REL))
        {
            ESP_LOGI(TAG, "FORCE CLOSE: close requested during the stop press; continuing to the closing press");
            force_close_retry_on_sequence_start(forceCloseHoldMsCached);
            return;
        }
    }

    // log-audit-20260515-009: reentry cooldown — block a second FC sequence
    // from firing in the cross-task race window where clear_force_close_state
    // has run on the comms task but garage_door.current_state has not yet
    // propagated to the HomeSpan task (audit observed reentry at 1.34 s after
    // the first press cleared, with HK still seeing CURR_OPEN). Strictly
    // additive to the existing CURR_CLOSED/CLOSING/0xFF safety gate above
    // and the in-progress TAS below; self-expires after
    // FORCE_CLOSE_REENTRY_COOLDOWN_MS so a legitimate retry minutes later
    // passes cleanly.
    //
    // Safety properties:
    //   * First-ever press: forceCloseClearedAtMs == 0 → gate passes.
    //   * Legitimate retry minutes later: elapsed >> 3000 → gate passes.
    //   * Auto-close TTC fires minutes after prior FC → passes cleanly.
    //   * ESP8266 49.7-day uint32 wrap between store and load: unsigned
    //     subtraction produces a huge cast value → gate passes (fail-OPEN).
    //   * Does NOT touch the .80 release-callback fix
    //     (send_force_close_release_then_maybe_retry).
    //   * Does NOT modify the 2-attempt mechanic.
    //   * Does NOT weaken the existing safety gate above.
    {
        _millis_t cleared = __atomic_load_n(&forceCloseClearedAtMs, __ATOMIC_ACQUIRE);
        if (cleared != 0)
        {
            _millis_t now = _millis();
            uint64_t elapsed = (uint64_t)(now - cleared);
            if (elapsed < FORCE_CLOSE_REENTRY_COOLDOWN_MS)
            {
                ESP_LOGW(TAG, "FORCE CLOSE: refusing — reentry cooldown (%llums since last sequence cleared, need %lums)",
                         (unsigned long long)elapsed, (unsigned long)FORCE_CLOSE_REENTRY_COOLDOWN_MS);
                return;
            }
        }
    }

    // Reject overlapping calls — if a sequence is already in flight, a second
    // POST during the press/release/gap windows could stomp the timer state
    // and emit duplicate or partial presses.
    // v31.2: atomic test-and-set replaces the v22 check-then-set pattern.
    // On dual-core ESP32 the WebServer task and the auto-close Ticker
    // (esp_timer task) run concurrently on different cores; pre-v31.2
    // both could pass `if (forceCloseInProgress)` and both set true,
    // launching two parallel sequences (doubled relay presses on the
    // same physical button). __atomic_test_and_set is one indivisible
    // operation: returns the OLD value and atomically sets the byte to
    // its "set" value. If the OLD value was already nonzero, another
    // caller already owns the flag — we bail. Acquire ordering pairs
    // with the __atomic_clear in clear_force_close_state below.
    if (__atomic_test_and_set(&forceCloseInProgress, __ATOMIC_ACQUIRE))
    {
        // Rate-limit the per-rejection log. iOS HomeKit / Apple home-hub
        // state-sync periodically fires bursts of redundant target=Closed
        // writes (observed 2026-05-08: 3 separate bursts of 6-13 close
        // commands within 1-2 seconds each). Each rejection is correctly
        // deflected here, but the per-rejection ESP_LOGW floods the
        // 16 KB on-device ring buffer and wraps preceding context out
        // before /showlog can be fetched. Same v46 / .72 pattern as the
        // SSE buffer-full and SEC1 TX-fail rate-limits: log the first
        // rejection immediately, suppress for 5 s, then emit a summary
        // line with the suppressed count on the next post-window fire.
        // Defense semantics unchanged — only log cadence drops.
        static uint32_t lastIgnoreLogMs = 0;
        static uint32_t ignoreSuppressed = 0;
        const uint32_t nowMs = (uint32_t)_millis();
        const uint32_t deltaMs = (lastIgnoreLogMs == 0) ? UINT32_MAX
                                                        : (nowMs - lastIgnoreLogMs);
        if (deltaMs > 5000UL)
        {
            if (ignoreSuppressed > 0)
            {
                ESP_LOGW(TAG, "FORCE CLOSE: ignoring request — a sequence is already in progress [+%u suppressed in last %ums — iOS HomeKit redundant-close burst]",
                         (unsigned)ignoreSuppressed, (unsigned)deltaMs);
            }
            else
            {
                ESP_LOGW(TAG, "FORCE CLOSE: ignoring request — a sequence is already in progress");
            }
            lastIgnoreLogMs = nowMs;
            ignoreSuppressed = 0;
        }
        else
        {
            ignoreSuppressed++;
        }
        return;
    }
    // We now own the busy flag (TAS atomically set it).

    // Clamp range covers BOTH mechanics — 2-attempt's traditional
    // 1000-10000 ms per-press AND single-hold's wider 1000-15000 ms
    // total continuous hold. The caller has already picked the
    // correct field (forceCloseHoldMs vs forceCloseHoldMsSingle) based
    // on the active mechanic; this just enforces the union upper bound.
    if (hold_ms < 1000)  hold_ms = 3500;
    if (hold_ms > 15000) hold_ms = 15000;
    forceCloseHoldMsCached = hold_ms;
    forceCloseAttempt = 0;
    __atomic_store_n(&fcStopOnly, stopOnly, __ATOMIC_RELEASE);
    // A flag left over from an earlier stop must not strip this sequence's cooldown.
    __atomic_store_n(&fcNoCooldownOnce, false, __ATOMIC_RELEASE);
    if (stopOnly)
        force_close_retry_cancel("close request on an opening door"); // a stop is never retried
    else
        force_close_retry_on_sequence_start(hold_ms);
    // forceCloseInProgress = true is implicit — TAS above already set it.
    // detach forceCloseGapTimer: defensive kill before starting a fresh
    // 2-attempt sequence — ensures no stale gap-timer from a prior aborted
    // sequence can fire concurrently with the new press 1.
    forceCloseGapTimer.detach();

    if (stopOnly)
    {
        ESP_LOGI(TAG, "FORCE CLOSE: door is opening; one press to stop it, no second press (hold=%lums)", hold_ms);
    }
    else if (forceCloseSingleHoldCached)
    {
        ESP_LOGI(TAG, "FORCE CLOSE: starting single-hold sequence (hold=%lums)", hold_ms);
    }
    else
    {
        ESP_LOGI(TAG, "FORCE CLOSE: starting 2-attempt sequence (hold=%lums, gap=%lums)", hold_ms, FORCE_CLOSE_GAP_MS);
    }
    send_force_close_press();
}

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


#else // USE_GDOLIB defined — provide no-op stubs so the six fork-added
      // entry points still link. Auto-close + force-close infrastructure
      // is Sec+1.0 packet-internal; there is no equivalent under gdolib.
      // v43 (audit W31): without these stubs, enabling -D USE_GDOLIB
      // produces six linker errors for the symbols declared in comms.h
      // (`update_auto_close_schedule`, `request_auto_close_reschedule`,
      // `auto_close_drain_pending_reschedule`, `door_command_force_close`,
      // `force_close_drain_pending_arm`, `force_close_drain_pending_clear`)
      // because every one of them is unconditionally referenced from
      // setup_comms / web.cpp / utilities.cpp / ratgdo.cpp.

void update_auto_close_schedule()        {}
void request_auto_close_reschedule()     {}
void auto_close_drain_pending_reschedule() {}
void door_command_force_close(uint32_t /*hold_ms*/) {}
void force_close_drain_pending_arm()     {}
void force_close_drain_pending_clear()   {}
void force_close_retry_cancel(const char * /*why*/) {}
bool force_close_in_progress() { return false; }
// HK-FC: same-shape stub for the gdolib path. cache lives only in the
// non-gdolib branch alongside door_command_force_close itself.
void comms_refresh_force_close_hold_ms() {}
void comms_refresh_force_close_single_hold() {}

#endif // not USE_GDOLIB

// Returns false when nothing went out (debounce drop or queue full); the
// watchdogs are then not armed and callers report the real door state.
// door_command_close() below is the void wrapper used as a TTC callback.
static bool door_command_close_impl()
{
#ifdef USE_GDOLIB
    gdo_door_close();
    return true;
#else
    bool sent = false;
    if (garage_door.pinModeObstructionSensor && !userConfig->getUseToggle())
    {
        sent = door_command(DoorAction::Close);
    }
    else
    {
        ESP_LOGI(TAG, "Toggle from current state: %s, target state: %s", DOOR_STATE(garage_door.current_state), DOOR_STATE(garage_door.target_state));
        if (garage_door.current_state == GarageDoorCurrentState::CURR_OPEN)
        {
            sent = door_command(DoorAction::Toggle);
        }
        else if (garage_door.current_state == GarageDoorCurrentState::CURR_STOPPED)
        {
            sent = door_command(DoorAction::Toggle);
        }
        else
        {
            ESP_LOGI(TAG, "Ignoring close request for current and target state");
        }
    }

    if (!sent)
        return false; // nothing went out: do not arm the watchdogs

    if (doorControlType == 2 && garage_door.closeDuration > 0)
    {
        // Sec+2.0 doors send us notifications as events happen, and an update every 5 minutes.
        // We may miss a notification which is why we have this test.
        // Sec+1.0 doors send a constant stream of status, so we get door uppdate every 500ms, so no need for this.
        // detach checkDoorCompleted: defensive kill before re-arming the
        // close-completion watchdog. Distinct from TTCtimer.
        checkDoorCompleted.detach(); // just in case.
        checkDoorCompleted.once_ms((garage_door.closeDuration + 3) * 1000, []()
                                   {
                                       // If this timer fires (was not cancelled when we get notification that door has stopped) then
                                       // we probably missed a status mesage, assume it's closed.
                                       ESP_LOGW(TAG, "Door did not close in expected time, assuming it is closed");
                                       notify_homekit_current_door_state_change(GarageDoorCurrentState::CURR_CLOSED);
                                       notify_homekit_target_door_state_change(GarageDoorTargetState::TGT_CLOSED);
                                       send_get_status(); // query in case we're wrong and it's stopped (Sec+2.0)
                                   });
    }
    // Check door starts to close
    // detach checkDoorMoving: defensive kill before re-arming the close-moving
    // watchdog. Distinct from TTCtimer.
    checkDoorMoving.detach(); // just in case!
    // 3000 (was 2000, from upstream e92b8a5): the Sec+1.0 home unit measures
    // 1.65-1.93 s from press to the first Opening/Closing report, within 70 ms
    // of the old limit. Only the constant changes; same esp_timer callback.
    checkDoorMoving.once_ms(3000, []()
                            {
                                // If this timer fires (was not cancelled when we get notification that door is closing) then
                                // it is likely that there is an error and door did not move from its open state.
                                // detach checkDoorCompleted (inside lambda): close-moving watchdog
                                // failed — abort the longer completion watchdog too.
                                checkDoorCompleted.detach();
                                ESP_LOGE(TAG, "Door is supposed to be closing but is not.  Current state: %s", DOOR_STATE(garage_door.current_state));
                                notify_homekit_current_door_state_change(GarageDoorCurrentState::CURR_OPEN);
                                notify_homekit_target_door_state_change(GarageDoorTargetState::TGT_OPEN); });
#endif
    return true;
}
void door_command_close()
{
    (void)door_command_close_impl();
}

static bool door_command_open_impl()
{
#ifdef USE_GDOLIB
    if (doorControlType == 2 && userConfig->getBuiltInTTC())
        gdo_set_time_to_close(0);

    gdo_door_open();
    return true;
#else
    if (!door_command(DoorAction::Open))
        return false; // nothing went out: do not arm the watchdogs

    if (doorControlType == 2 && garage_door.openDuration > 0)
    {
        // Sec+2.0 doors send us notifications as events happen, and an update every 5 minutes.
        // We may miss a notification which is why we have this test.
        // Sec+1.0 doors send a constant stream of status, so we get door uppdate every 500ms, so no need for this.
        // detach checkDoorCompleted: defensive kill before re-arming the
        // open-completion watchdog. Distinct from TTCtimer.
        checkDoorCompleted.detach(); // just in case.
        checkDoorCompleted.once_ms((garage_door.openDuration + 3) * 1000, []()
                                   {
                                       // If this timer fires (was not cancelled when we get notification that door has stopped) then
                                       // we probably missed a status mesage, assume it's open.
                                       ESP_LOGW(TAG, "Door did not open in expected time, assuming it is open");
                                       notify_homekit_current_door_state_change(GarageDoorCurrentState::CURR_OPEN);
                                       notify_homekit_target_door_state_change(GarageDoorTargetState::TGT_OPEN);
                                       send_get_status(); // query in case we're wrong and it's stopped (Sec+2.0)
                                   });
    }
    // Check door starts to open
    // detach checkDoorMoving: defensive kill before re-arming the open-moving
    // watchdog. Distinct from TTCtimer.
    checkDoorMoving.detach(); // just in case!
    // 3000 (was 2000, from upstream e92b8a5): the Sec+1.0 home unit measures
    // 1.65-1.93 s from press to the first Opening/Closing report, within 70 ms
    // of the old limit. Only the constant changes; same esp_timer callback.
    checkDoorMoving.once_ms(3000, []()
                            {
                                // If this timer fires (was not cancelled when we get notification that door is opening) then
                                // it is likely that there is an error and door did not move from its closed state.
                                // detach checkDoorCompleted (inside lambda): open-moving watchdog
                                // failed — abort the longer completion watchdog too.
                                checkDoorCompleted.detach();
                                ESP_LOGE(TAG, "Door is supposed to be opening but is not.  Current state: %s", DOOR_STATE(garage_door.current_state));
                                // A door stopped part-way that ignored the press is still
                                // stopped part-way. Reporting Closed here showed a half-open
                                // door as shut (2026-12-11 13:54:25).
                                if (garage_door.current_state == GarageDoorCurrentState::CURR_STOPPED)
                                {
                                    notify_homekit_current_door_state_change(GarageDoorCurrentState::CURR_STOPPED);
                                    return;
                                }
                                notify_homekit_current_door_state_change(GarageDoorCurrentState::CURR_CLOSED);
                                notify_homekit_target_door_state_change(GarageDoorTargetState::TGT_CLOSED); });
#endif
    return true;
}
void door_command_open()
{
    (void)door_command_open_impl();
}

GarageDoorCurrentState open_door()
{
    force_close_retry_cancel("open request");
#ifndef USE_GDOLIB
    // An Open while a force-close sequence is between presses (the 500 ms
    // callback window after a hold, or the 1.5 s gap) cancels the rest of it.
    // The hold itself is handled by the TTCtimer branch below. This cannot
    // take back a press the opener already accepted: the door may still
    // start closing. Deferred clear, because this runs off loopTask; the
    // release callback then sends its release and skips attempt 2, and the
    // drain detaches the gap timer.
    if (!TTCtimer.active() && force_close_in_progress())
    {
        ESP_LOGI(TAG, "FORCE CLOSE: cancelled by open request (between presses)");
        request_force_close_clear("open request between force-close presses");
        open_intent_set(); // the press already sent may still start the close
    }
#endif
    if (TTCtimer.active())
    {
        // We are in a time-to-close delay timeout.
        // Effect of open is to cancel the timeout (leaving door open)
        ESP_LOGI(TAG, "Door assumed to be open, canceling TTC delay timer");
#ifndef USE_GDOLIB
        // Was the timer a force-close hold (not an ordinary time-to-close delay)?
        const bool wasForceCloseHold = force_close_in_progress();
        if (wasForceCloseHold)
            open_intent_set(); // the held press may already have been accepted
#endif
        // detach TTCtimer: open_door cancels TTC delay (or force-close press
        // hold). v40/W15: paired with request_force_close_clear() below.
        TTCtimer.detach();
        // v40 (audit W15): if a force-close was using TTCtimer for its
        // press hold, the in-progress flag would otherwise leak — the
        // TTC release callback never fires after detach. Same v17 pattern,
        // never propagated to this open_door site.
        request_force_close_clear("open_door during TTC/force-close window");
#ifndef USE_GDOLIB
        // If that timer was a force-close hold, its release will now never be
        // sent. Send it here so the next press is not ignored by the opener.
        release_unreleased_fc_press("open request cancelled the hold");
        // The cancelled delay also left its light-button presses unreleased
        // (see the Closing branch of update_door_state).
        if (doorControlType == 1)
            sec1_light_release(2);
#endif
        // Reset light to state it was at before delay start.
        set_light(TTCwasLightOn);
        // This will force us to send current state to browser, so it reports correct state.
        last_reported_garage_door.current_state = (GarageDoorCurrentState)0xFF;
#ifndef USE_GDOLIB
        // A force-close press on an opening door leaves it Stopped with the
        // hold still running for a few seconds. An Open tapped then used to
        // cancel the hold and do nothing else, reporting Open for a door that
        // was stopped half-way. Carry on below and open it.
        if (!(wasForceCloseHold && garage_door.current_state == GarageDoorCurrentState::CURR_STOPPED))
            return GarageDoorCurrentState::CURR_OPEN;
        ESP_LOGI(TAG, "Door is stopped part-way; opening it");
#else
        return GarageDoorCurrentState::CURR_OPEN;
#endif
    }

    // safety. Snapshot once: loopTask (status parser) and esp_timer (watchdog
    // lambdas) can change garage_door.current_state while we run here on the
    // HomeSpan task.
    const GarageDoorCurrentState cur = garage_door.current_state;
    if (cur == GarageDoorCurrentState::CURR_OPEN || cur == GarageDoorCurrentState::CURR_OPENING)
    {
        // upstream 1ebbd8f (issue 159): on Sec+1.0 an "open" while already
        // opening is a wall-button press, which STOPS the door. Ignore it.
        ESP_LOGI(TAG, "Door already %s; ignored request", DOOR_STATE(cur));
        // Reset last reported to we will update browser with actual state.
        last_reported_garage_door.current_state = (GarageDoorCurrentState)0xFF;
        if (doorControlType == 2 && cur == GarageDoorCurrentState::CURR_OPENING)
        {
            // Sec+2.0 is event driven; a missed packet can leave a stale
            // OPENING that would now refuse every open. Ask for status so
            // it heals instead of silently sticking.
            send_get_status();
        }
        return cur;
    }

    if (cur == GarageDoorCurrentState::CURR_CLOSING)
    {
        ESP_LOGI(TAG, "Door is closing; do stop");
#ifdef USE_GDOLIB
        gdo_door_stop();
#else
        if (!door_command(DoorAction::Stop))
            return garage_door.current_state; // dropped: report the real state
        // Re-open follow-up is Sec+2.0 only: a Sec+1.0 opener reverses to
        // Opening by itself on a press while closing, and a second press
        // would stop that reversal.
        if (doorControlType == 2 && userConfig->getReverseOnStop())
            __atomic_store_n(&stopFollowUp, enc_pending(true), __ATOMIC_RELEASE);
#endif
        return GarageDoorCurrentState::CURR_STOPPED;
    }
#ifndef USE_GDOLIB
    // A press on a door stopped part-way may send it down instead of up.
    if (cur == GarageDoorCurrentState::CURR_STOPPED)
        open_intent_set();
#endif
    ESP_LOGI(TAG, "Opening door");
    if (!door_command_open_impl())
        return garage_door.current_state; // dropped (debounce) or queue full
    return GarageDoorCurrentState::CURR_OPENING;
}

void TTCtimerFn(void (*callback)(), bool light, bool sound)
{
    if (TTCiterations > 0)
    {
        // dry contact cannot control lights
        if (doorControlType != 3)
        {
            if (light && (TTCiterations % 2 == 0))
            {
#ifndef USE_GDOLIB
                // only SEC+1,0
                if (doorControlType == 1)
                {
                    // just do a press
                    sec1_light_press();
                }
                else
#endif
                {
                    // If light is on, turn it off.  If off, turn it on.
                    set_light((TTCiterations % 4) != 0, false);
                }
            }
        }
#ifdef RATGDO32_DISCO
        if (sound)
        {
            tone(BEEPER_PIN, 1300, 125);
        }
#endif
        TTCiterations--;
    }
    else
    {
        // detach TTCtimer: normal TTC countdown end — TTCiterations hit zero.
        // The force-close press (if any) has already dispatched on a prior
        // iteration; this path runs after the press, so no in-flight
        // forceCloseInProgress to unwind here.
        TTCtimer.detach();
        ESP_LOGI(TAG, "End of function delay timer");
#ifndef USE_GDOLIB
        // only SEC+1,0
        if (doorControlType == 1)
        {
            // sec1_light_release(2, 250);
            sec1_light_release(4);
        }
#endif
        // delay so that set_light() can do its thing
        callbackDelay.once_ms(TTCinterval * 2, [callback]()
                              {
#ifdef ESP8266
                                  schedule_recurrent_function_us([callback]()
                                                                 {
                                                                     if (callback == sync_and_restart)
                                                                         ESP_LOGI(TAG, "Calling delayed function: sync_and_restart()");
                                                                     else if (callback == door_command_close)
                                                                         ESP_LOGI(TAG, "Calling delayed function: door_command_close()");
                                                                     else
                                                                         ESP_LOGI(TAG, "Calling delayed function at: 0x%08lX", (uint32_t)callback);

                                                                     if (callback)
                                                                         callback();
                                                                     return false; // run the fn only once
                                                                 },
                                                                 0); // zero micro seconds (run asap)
#else
                                  if (callback == sync_and_restart)
                                      ESP_LOGI(TAG, "Calling delayed function: sync_and_restart()");
                                  else if (callback == door_command_close)
                                      ESP_LOGI(TAG, "Calling delayed function: door_command_close()");
                                  else
                                      ESP_LOGI(TAG, "Calling delayed function at: 0x%08lX", (uint32_t)callback);

                                  if (callback)
                                      callback();
#endif
                              });
    }
}

// Call function after ms milliseconds during which we flash and beep
//
// preempt_force_close (default true): if an in-flight force-close was using
// TTCtimer for its press hold, the .detach() below would orphan
// forceCloseInProgress (the release callback that would clear it never fires).
// External callers (door_command_close TTC delay, recovery sync_and_restart,
// homekit testDelayFn, serialCLI) take the default — TTC arm-fresh preempts
// in-flight force-close per user direction (QUEUE.md W47 acceptance). The
// force-close press path itself (send_force_close_press at :2825) calls
// delayFnCall to schedule its own release; that caller MUST opt out
// (preempt_force_close=false) or it would tear down its own 2-attempt sequence
// (forceCloseAttempt resets to 0 before the release callback fires, dropping
// press 2 silently). Gated under #ifndef USE_GDOLIB because
// request_force_close_clear is itself USE_GDOLIB-gated; under USE_GDOLIB the
// force-close path doesn't run, so the parameter is a no-op.
void delayFnCall(uint32_t ms, void (*callback)(), bool preempt_force_close)
{
    bool light = userConfig->getTTClight(); // Whether to flash light during delay
#ifdef RATGDO32_DISCO
    bool sound = userConfig->getTTCsound(); // Whether to beep during delay (disco beeper)
#else
    bool sound = false; // No beeper on non-disco boards; tone() is DISCO-gated anyway
#endif

    // detach TTCtimer: arm-fresh — clobber any prior TTC delay before re-arming.
    TTCtimer.detach();                 // Terminate existing timer if any
#ifndef USE_GDOLIB
    if (preempt_force_close)
    {
        request_force_close_clear("delayFnCall arm-fresh during force-close window");
    }
#endif
    TTCiterations = ms / TTCinterval;  // Number of times to go through loop
    TTCwasLightOn = garage_door.light; // Current state of light
    ESP_LOGI(TAG, "Start function delay timer for %lums (%d iterations)", ms, TTCiterations);
    TTCendTime = _millis() + (_millis_t)ms;
    TTCtimer.attach_ms(TTCinterval, [callback, light, sound]()
                       {
#ifdef ESP8266
                           schedule_recurrent_function_us([callback, light, sound]()
                                                          {
                                                              TTCtimerFn(callback, light, sound);
                                                              return false; // run the fn only once
                                                          },
                                                          0); // zero micro seconds (run asap)
#else
                           TTCtimerFn(callback, light, sound);
#endif
                       });
}

GarageDoorCurrentState close_door(bool bypass_ttc)
{
    force_close_retry_cancel("close request");
#ifndef USE_GDOLIB
    open_intent_clear();
#endif
    // Snapshot once (see open_door). Note: the force-close path never comes
    // through here on Sec+1.0 (door_command_force_close -> send_force_close_press),
    // so this guard cannot swallow a force-close attempt or retry.
    const GarageDoorCurrentState cur = garage_door.current_state;
    if (cur == GarageDoorCurrentState::CURR_CLOSED || cur == GarageDoorCurrentState::CURR_CLOSING)
    {
        // upstream 1ebbd8f (issue 159): on Sec+1.0 a "close" while already
        // closing is a wall-button press, which STOPS the door. Ignore it.
        ESP_LOGI(TAG, "Door already %s; ignored request", DOOR_STATE(cur));
        // Reset last reported to we will update browser with actual state.
        last_reported_garage_door.current_state = (GarageDoorCurrentState)0xFF;
        if (doorControlType == 2 && cur == GarageDoorCurrentState::CURR_CLOSING)
        {
            send_get_status(); // heal a stale CLOSING from a missed Sec+2.0 packet
        }
        return cur;
    }

    cancel_builtin_TTC_countdown();

    if (cur == GarageDoorCurrentState::CURR_OPENING)
    {
        ESP_LOGI(TAG, "Door already opening; do stop");
#ifdef USE_GDOLIB
        gdo_door_stop();
#else
        if (!door_command(DoorAction::Stop))
            return garage_door.current_state; // dropped: no stop went out, so no follow-up close
        if (doorControlType != 3 && userConfig->getReverseOnStop())
            __atomic_store_n(&stopFollowUp, enc_pending(false), __ATOMIC_RELEASE);
        else
            ESP_LOGI(TAG, "Door will stay stopped until the next command");
#endif
        return GarageDoorCurrentState::CURR_STOPPED;
    }

    if (bypass_ttc && TTCtimer.active())
    {
        ESP_LOGI(TAG, "Canceling TTC delay timer for hardwired control");
        // detach TTCtimer: hardwired close bypass cancels TTC delay (or
        // force-close press hold). v40/W15: paired with
        // request_force_close_clear() below.
        TTCtimer.detach();
        // v40 (audit W15): same v17 leak pattern propagated here. If the
        // timer being killed was a force-close press 1 hold, the release
        // callback is gone — request_force_close_clear unwinds the state.
        request_force_close_clear("close_door bypass_ttc during force-close window");
#ifndef USE_GDOLIB
        // Same as open_door: the cancelled timer never sends its releases.
        release_unreleased_fc_press("wired close cancelled the hold");
        if (doorControlType == 1)
            sec1_light_release(2);
#endif
        set_light(TTCwasLightOn);
    }

    bool immediateClose = (userConfig->getTTCseconds() == 0) || bypass_ttc;
    if (immediateClose)
    {
        if (bypass_ttc && userConfig->getTTCseconds() != 0)
        {
            ESP_LOGI(TAG, "Bypassing time-to-close delay for hardwired control");
        }
        ESP_LOGI(TAG, "Closing door");
        if (!door_command_close_impl())
            return garage_door.current_state; // dropped (debounce) or queue full
    }
    else
    {
        if (TTCtimer.active())
        {
            // We are in a time-to-close delay timeout, cancel the timeout
            ESP_LOGI(TAG, "Door in time-to-close delay, request to close ignored, TTC will continue");
            // detach TTCtimer: site below is in commented-out
            // /* two closes in-a-row */ block — not analysed (dead code).
            /* two closes in-a-row shoud not cancel TTC? Require an open request to cancel TTC
            ESP_LOGI(TAG, "Close: Canceling TTC delay timer");
            TTCtimer.detach();
            // Reset light to state it was at before delay start.
            set_light(TTCwasLightOn);
            return GarageDoorCurrentState::CURR_OPEN;
            */
        }
        else
        {
            ESP_LOGI(TAG, "Delay door close by %d seconds", userConfig->getTTCseconds());
#ifdef USE_GDOLIB
            if (doorControlType == 2 && userConfig->getBuiltInTTC())
            {
                gdo_set_time_to_close(userConfig->getTTCseconds());
            }
            else
            {
                delayFnCall(userConfig->getTTCseconds() * 1000, door_command_close);
            }
#else
            delayFnCall(userConfig->getTTCseconds() * 1000, door_command_close);
#endif // USE_GDOLIB
        }
    }
    return GarageDoorCurrentState::CURR_CLOSING;
}

#ifndef USE_GDOLIB
// Reverse-on-stop consumer. Called at the end of update_door_state(), so it
// runs on the task that processes GDO status. See the stopFollowUp comment.
static void stop_follow_up_consume(GarageDoorCurrentState current_state)
{
    uint32_t w = __atomic_load_n(&stopFollowUp, __ATOMIC_ACQUIRE);
    if (w == 0)
        return; // always the case when reverse-on-stop is off

    const uint32_t ageMs = pending_age_ms(w);
    const bool stopped = (current_state == GarageDoorCurrentState::CURR_STOPPED);
    const bool atEnd = (current_state == GarageDoorCurrentState::CURR_OPEN ||
                        current_state == GarageDoorCurrentState::CURR_CLOSED);
    if (!stopped && !atEnd && ageMs < STOP_FOLLOW_UP_WINDOW_MS)
        return; // still moving, still inside the window: keep waiting

    // Take the word before acting, so the command below cannot be issued twice
    // and so close_door()/open_door() cannot see a stale request. If the claim
    // fails, another task cleared or replaced it; the next status re-evaluates.
    if (!claim_word(&stopFollowUp, &w, 0u))
        return;

    if (!stopped || ageMs >= STOP_FOLLOW_UP_WINDOW_MS)
    {
        if (!atEnd)
            ESP_LOGI(TAG, "No stopped report within %lums of our stop command (%s after %lums), no follow-up command sent",
                     (unsigned long)STOP_FOLLOW_UP_WINDOW_MS, DOOR_STATE(current_state), (unsigned long)ageMs);
        return;
    }
    // Read the setting before the force-close checks, so nothing slow sits
    // between those checks and the command or timer arm below.
    const uint32_t ttcSeconds = userConfig->getTTCseconds();
    cancel_builtin_TTC_countdown();
    if (__atomic_load_n(&forceCloseInProgress, __ATOMIC_ACQUIRE))
    {
        ESP_LOGI(TAG, "Reverse on stop: force-close in progress, follow-up dropped");
        return;
    }
    if (TTCtimer.active())
    {
        ESP_LOGI(TAG, "Reverse on stop: delay timer already running, follow-up dropped");
        return;
    }

    if (w & 1u)
    {
        ESP_LOGI(TAG, "Reverse on stop: door stopped, re-opening");
        (void)door_command_open_impl();
        return;
    }

    // Close, with the same time-to-close warning as any other close request.
    // preempt_force_close=false: this must never tear down a force-close.
    if (ttcSeconds == 0)
    {
        (void)door_command_close_impl();
        ESP_LOGI(TAG, "Reverse on stop: door stopped, closing");
    }
    else
    {
        delayFnCall(ttcSeconds * 1000, door_command_close, false);
        ESP_LOGI(TAG, "Reverse on stop: door stopped, closing after %lu second delay", (unsigned long)ttcSeconds);
    }
}
#endif // not USE_GDOLIB

#if defined(ESP8266) || !defined(USE_GDOLIB)
GarageDoorCurrentState toggle_door(bool bypass_ttc)
{
    force_close_retry_cancel("toggle request");
#ifndef USE_GDOLIB
    open_intent_clear();
#endif
    ESP_LOGI(TAG, "Toggling door via hardwired control");
    if (doorControlType == 3)
    {
        ESP_LOGW(TAG, "Toggle requested in dry contact mode; ignored");
        return garage_door.current_state;
    }

    if (TTCtimer.active())
    {
        ESP_LOGI(TAG, "Canceling TTC delay timer prior to toggle");
        // detach TTCtimer: hardwired toggle cancels TTC delay (or force-close
        // press hold). v40/W15: paired with request_force_close_clear() below.
        TTCtimer.detach();
        // v40 (audit W15): third site for the same v17 leak pattern.
        // toggle_door (hardwired control) cancelling TTCtimer can clobber
        // a force-close press hold; request_force_close_clear unwinds.
        request_force_close_clear("toggle_door during force-close window");
#ifndef USE_GDOLIB
        // Same as open_door: the cancelled timer never sends its releases.
        release_unreleased_fc_press("wired toggle cancelled the hold");
        if (doorControlType == 1)
            sec1_light_release(2);
#endif
        set_light(TTCwasLightOn);
    }

    if (bypass_ttc && userConfig->getTTCseconds() != 0)
    {
        ESP_LOGI(TAG, "Bypassing time-to-close delay for hardwired toggle");
    }

    door_command(DoorAction::Toggle);
    return garage_door.current_state;
}
#endif

#ifndef USE_GDOLIB
void send_get_status()
{
    // only used with SECURITY2.0
    if (doorControlType != 2)
        return;

    PacketData d;
    d.type = PacketDataType::NoData;
    d.value.no_data = NoData();
    Packet pkt = Packet(PacketCommand::GetStatus, d, id_code);
    PacketAction pkt_ac = {pkt, true, 0};
    if (!txQueuePush(&pkt_ac))
    {
        ESP_LOGE(TAG, "packet queue full, dropping get status pkt");
    }
}

void send_get_openings()
{
    // only used with SECURITY2.0
    if (doorControlType != 2)
        return;

    PacketData d;
    d.type = PacketDataType::Unknown;
    d.value.unknown = UnknownCommandData();
    d.value.unknown.flags = 0x01;
    Packet pkt = Packet(PacketCommand::GetOpenings, d, id_code);
    PacketAction pkt_ac = {pkt, true, 0};
    if (!txQueuePush(&pkt_ac))
    {
        ESP_LOGE(TAG, "packet queue full, dropping get openings pkt");
    }
}

void send_get_battery()
{
    // only used with SECURITY2.0
    if (doorControlType != 2)
        return;

    PacketData d;
    d.type = PacketDataType::Unknown;
    d.value.unknown = UnknownCommandData();
    d.value.unknown.flags = 0x05;
    Packet pkt = Packet(PacketCommand::GetBattery, d, id_code);
    PacketAction pkt_ac = {pkt, true, 0};
    if (!txQueuePush(&pkt_ac))
    {
        ESP_LOGE(TAG, "packet queue full, dropping get battery pkt");
    }
}

void send_cancel_ttc()
{
    // only used with SECURITY2.0
    if (doorControlType != 2)
        return;

    cancel_builtin_TTC_countdown();

    PacketData d;
    d.type = PacketDataType::CancelTtc;
    d.value.cancel_ttc.state = CancelTtcState::Cancel;
    d.value.cancel_ttc.flags = 0x01;
    Packet pkt = Packet(PacketCommand::CancelTtc, d, id_code);
    PacketAction pkt_ac = {pkt, true, 0};
    if (!txQueuePush(&pkt_ac))
    {
        ESP_LOGE(TAG, "packet queue full, dropping cancel ttc pkt");
    }
}

void send_set_ttc(uint16_t seconds)
{
    // only used with SECURITY2.0
    if (doorControlType != 2)
        return;

    PacketData d;
    d.type = PacketDataType::SetTtc;
    d.value.set_ttc.seconds = seconds;
    d.value.set_ttc.flags = 0x01;
    Packet pkt = Packet(PacketCommand::SetTtc, d, id_code);
    PacketAction pkt_ac = {pkt, true, 0};
    if (!txQueuePush(&pkt_ac))
    {
        ESP_LOGE(TAG, "packet queue full, dropping set ttc pkt");
    }
}
#endif

#ifdef USE_GDOLIB
bool set_lock(bool value, bool verify)
{
    // return value: true = lock state changed, else state unchanged
    if (verify && (garage_door.current_lock == ((value) ? LockCurrentState::CURR_LOCKED : LockCurrentState::CURR_UNLOCKED)))
    {
        ESP_LOGI(TAG, "Remote locks already %s; ignored request", (value) ? "locked" : "unlocked");
        // Reset last reported to we will update browser with actual state.
        last_reported_garage_door.current_lock = (LockCurrentState)0xFF;
        return false;
    }

    garage_door.target_lock = (value) ? TGT_LOCKED : TGT_UNLOCKED;
    ESP_LOGI(TAG, "Set Garage Door Remote locks: %s", (value) ? "locked" : "unlocked");
    if (value)
        gdo_lock();
    else
        gdo_unlock();
    return true;
}
#else  // USE_GDOLIB
bool set_lock(bool value, bool verify)
{
    // return value: true = lock state changed, else state unchanged
    if (verify && (garage_door.current_lock == ((value) ? LockCurrentState::CURR_LOCKED : LockCurrentState::CURR_UNLOCKED)))
    {
        ESP_LOGI(TAG, "Remote locks already %s; ignored request", (value) ? "locked" : "unlocked");
        // Reset last reported to we will update browser with actual state.
        last_reported_garage_door.current_lock = (LockCurrentState)0xFF;
        return false;
    }
    if (verify)
    {
        // upstream 882ab3d (issue 159): a duplicate request while the first is
        // still in flight would, on Sec+1.0, press the toggle button twice.
        // Claim the slot BEFORE sending (CAS, so two tasks cannot both pass);
        // released below if the press never made it onto the queue.
        uint32_t ageMs = 0;
        if (!claim_pending(&lockCmdPending, value, &ageMs))
        {
            ESP_LOGI(TAG, "Lock %s command already pending (%ums); ignored duplicate request",
                     (value) ? "on" : "off", (unsigned)ageMs);
            last_reported_garage_door.current_lock = (LockCurrentState)0xFF;
            return false;
        }
    }

    PacketData data;
    data.type = PacketDataType::Lock;
    data.value.lock.lock = (value) ? LockState::On : LockState::Off;
    garage_door.target_lock = (value) ? TGT_LOCKED : TGT_UNLOCKED;
    ESP_LOGI(TAG, "Set Garage Door Remote locks: %s", (value) ? "locked" : "unlocked");

    // SECURITY1.0
    if (doorControlType == 1)
    {
        data.value.lock.pressed = true;
        data.value.cmd = secplus1Codes::LockButtonPress;
        Packet pkt = Packet(PacketCommand::Lock, data, id_code);
        PacketAction pkt_ac = {pkt, true, 0};

        if (!txQueuePush(&pkt_ac))
        {
            ESP_LOGE(TAG, "packet queue full, dropping lock pkt");
            if (verify)
                __atomic_store_n(&lockCmdPending, 0u, __ATOMIC_RELEASE); // nothing went out
            return false;
        }
        // button release. If a release push fails the press already went
        // out, so the pending claim is kept (same policy as door_command).
        pkt_ac.pkt.m_data.value.lock.pressed = false;
        pkt_ac.pkt.m_data.value.cmd = secplus1Codes::LockButtonRelease;
        if (!txQueuePush(&pkt_ac))
        {
            ESP_LOGE(TAG, "packet queue full, dropping lock pkt");
            return false;
        }
        // repeat the release
        if (!txQueuePush(&pkt_ac))
        {
            ESP_LOGE(TAG, "packet queue full, dropping lock pkt");
            return false;
        }
    }
    // SECURITY2.0
    else
    {
        Packet pkt = Packet(PacketCommand::Lock, data, id_code);
        PacketAction pkt_ac = {pkt, true, 0};
        if (!txQueuePush(&pkt_ac))
        {
            ESP_LOGE(TAG, "packet queue full, dropping lock pkt");
            if (verify)
                __atomic_store_n(&lockCmdPending, 0u, __ATOMIC_RELEASE); // nothing went out
            return false;
        }
    }
    return true;
}
#endif // USE_GDOLIB

#ifdef USE_GDOLIB
bool set_light(bool value, bool verify)
{
    ESP_LOGI(TAG, "Set Garage Door Light: %s", (value) ? "on" : "off");
    if (value)
        gdo_light_on_check(verify);
    else
        gdo_light_off_check(verify);
    // Reset last reported to we will update browser with actual state.
    last_reported_garage_door.light = !value;
    return true;
}
#else

bool sec1_light_press(uint32_t delay)
{
    PacketData data;
    data.type = PacketDataType::Light;
    data.value.light.light = LightState::On;
    data.value.light.pressed = true;
    data.value.cmd = secplus1Codes::LightButtonPress;
    Packet pkt = Packet(PacketCommand::Light, data, id_code);
    PacketAction pkt_ac = {pkt, true, delay};

    if (!txQueuePush(&pkt_ac))
    {
        ESP_LOGE(TAG, "packet queue full, dropping light press pkt");
        return false;
    }
    // this better emulates wall panel
    if (garage_door.wallPanelEmulated)
    {
        sec1_poll_status(secplus1Codes::QueryLightLockStatus);
    }
    return true;
}

void sec1_light_release(uint8_t howManyReleases, uint32_t delay)
{
    PacketData data;
    data.type = PacketDataType::Light;
    data.value.light.light = LightState::On;
    data.value.light.pressed = false;
    data.value.cmd = secplus1Codes::LightButtonRelease;
    Packet pkt = Packet(PacketCommand::Light, data, id_code);
    PacketAction pkt_ac = {pkt, true, delay};

    for (int numReleases = 0; numReleases < std::max(2, (int)howManyReleases); numReleases++)
    {
        if (!txQueuePush(&pkt_ac))
        {
            ESP_LOGE(TAG, "packet queue full, dropping light release pkt #%d", numReleases);
        }
    }
}

bool set_light(bool value, bool verify)
{
    // Same start-up window as door_command(): a light press makes the opener
    // reply, which would be mistaken for a wall panel.
    if (doorControlType == 1 && !wallPanelDetected && !garage_door.wallPanelEmulated)
    {
        ESP_LOGW(TAG, "Light command ignored: still starting up (looking for a wall panel)");
        return false;
    }
    // return value: true = light state changed, else state unchanged
    if (verify && (garage_door.light == value))
    {
        ESP_LOGI(TAG, "Light already %s; ignored request", (value) ? "on" : "off");
        // Reset last reported to we will update browser with actual state.
        last_reported_garage_door.light = !value;
        return false;
    }
    if (verify)
    {
        // upstream 882ab3d (issue 159): on Sec+1.0 set_light is a toggle whatever
        // value was asked for, so a duplicate ON while the first is in flight
        // turns the light back off. verify=false callers (TTC flash on the
        // esp_timer task, serial CLI) neither check nor set this.
        // Claim the slot BEFORE sending (CAS, so two tasks cannot both pass);
        // released below if the press never made it onto the queue.
        uint32_t ageMs = 0;
        if (!claim_pending(&lightCmdPending, value, &ageMs))
        {
            ESP_LOGI(TAG, "Light %s command already pending (%ums); ignored duplicate request",
                     (value) ? "on" : "off", (unsigned)ageMs);
            last_reported_garage_door.light = !value;
            return false;
        }
    }

    ESP_LOGI(TAG, "Set Garage Door Light: %s", (value) ? "on" : "off");

    // SECURITY+1.0
    if (doorControlType == 1)
    {
        // only can toggle the light
        if (!sec1_light_press())
        {
            if (verify)
                __atomic_store_n(&lightCmdPending, 0u, __ATOMIC_RELEASE); // nothing went out
            return false;
        }
        sec1_light_release();
    }
    // SECURITY+2.0
    else
    {
        PacketData data;
        data.type = PacketDataType::Light;
        data.value.light.light = (value) ? LightState::On : LightState::Off;
        Packet pkt = Packet(PacketCommand::Light, data, id_code);
        PacketAction pkt_ac = {pkt, true, 0};
        if (!txQueuePush(&pkt_ac))
        {
            ESP_LOGE(TAG, "packet queue full, dropping light pkt");
            if (verify)
                __atomic_store_n(&lightCmdPending, 0u, __ATOMIC_RELEASE); // nothing went out
            return false;
        }
        if (verify)
            send_get_status();
    }
    return true;
}

void toggle_light()
{
    set_light(!garage_door.light, true);
}
#endif // USE_GDOLIB

void manual_recovery()
{
    if (!force_recover.enable)
        return;

    // Don't check for manual recovery if in midst of a time-to-close delay
    if (TTCtimer.active())
        return;

    // Increment counter every time button is pushed.  If we hit 5 in 3 seconds,
    // go to WiFi recovery mode
    if (force_recover.push_count++ == 0)
    {
        ESP_LOGI(TAG, "Push count start");
        force_recover.timeout = _millis() + 3000;
    }
    else if ((int32_t)(_millis() - force_recover.timeout) > 0)
    {
        ESP_LOGI(TAG, "Push count reset");
        force_recover.push_count = 0;
    }
    ESP_LOGI(TAG, "Push count %d", force_recover.push_count);

    if (force_recover.push_count >= 5)
    {
        ESP_LOGI(TAG, "Request to boot into soft access point mode in %d seconds", force_recover_delay);
        userConfig->set(cfg_softAPmode, true);
        ESP8266_SAVE_CONFIG();
        delayFnCall(force_recover_delay * 1000, sync_and_restart);
    }
}

uint32_t is_ttc_active()
{
    if (!TTCtimer.active())
        return 0;
    // return number of seconds remaining in the time-to-close timer
    return (uint32_t)std::max((int32_t)1, (int32_t)((TTCendTime + 1000 - _millis()) / 1000));
}

#ifndef USE_GDOLIB
/*************************** OBSTRUCTION DETECTION **************************
 *
 */
void obstruction_timer()
{
    if (get_obstruction_from_status)
        return;

    _millis_t current_millis = _millis();
    static _millis_t last_millis = 0;

    // the obstruction sensor has 3 states: clear (HIGH with LOW pulse every 7ms), obstructed (HIGH), asleep (LOW)
    // the transitions between awake and asleep are tricky because the voltage drops slowly when falling asleep
    // and is high without pulses when waking up

    // If at least 3 low pulses are counted within 50ms, the door is awake, not obstructed and we don't have to check anything else

    const uint32_t CHECK_PERIOD = 50;
    const uint32_t PULSES_LOWER_LIMIT = 3;
    if ((uint32_t)(current_millis - last_millis) > CHECK_PERIOD)
    {
        // Atomically read and reset the pulse count to prevent race with ISR
        noInterrupts();
        uint32_t pulse_count = obstruction_sensor.low_count;
        obstruction_sensor.low_count = 0;
        interrupts();

        // check to see if we got more then PULSES_LOWER_LIMIT pulses
        if (pulse_count > PULSES_LOWER_LIMIT)
        {
            // We're getting pulses, so pin detection is working
            obstruction_sensor.pin_ever_changed = true;
            if (!garage_door.pinModeObstructionSensor)
            {
                garage_door.pinModeObstructionSensor = true;
                ESP_LOGI(TAG, "Pin-based obstruction detection active");
            }

            // Only update if we are changing state
            if (garage_door.obstructed)
            {
                ESP_LOGI(TAG, "Obstruction: Clear (ISR) (%s)", timeString());
                notify_homekit_obstruction(false);
                digitalWrite(STATUS_OBST_PIN, HIGH);
            }
        }
        else if (pulse_count == 0)
        {
#if defined(ESP8266) || defined(GRGDO1_V2)
            // LOW?
            if (!digitalRead(INPUT_OBST_PIN))
#else
            // HIGH? (pin inversion on RATDGO32/RATDGO32 DISCO (ESP32))
            if (digitalRead(INPUT_OBST_PIN))
#endif
            {
                // likely asleep
                obstruction_sensor.last_asleep = current_millis;
                obstruction_sensor.pin_ever_changed = true;
            }
            else
            {
                // was last asleep more than 700ms ago, then there is an obstruction present
                if ((uint32_t)(current_millis - obstruction_sensor.last_asleep) > 700)
                {
                    // Don't trust a HIGH pin that has never changed - likely floating/stuck
                    if (!obstruction_sensor.pin_ever_changed)
                    {
                        // Pin has been HIGH since boot, probably no sensor connected
                        return;
                    }

                    // Only update if we are changing state
                    if (!garage_door.obstructed)
                    {
                        ESP_LOGI(TAG, "Obstruction: Detected (ISR) (%s)", timeString());
                        notify_homekit_obstruction(true);
                        digitalWrite(STATUS_OBST_PIN, LOW);
                        if (motionTriggers.bit.obstruction)
                        {
                            notify_homekit_motion(true);
                        }
                    }
                }
            }
        }

        last_millis = current_millis;
    }
}
#endif // !USE_GDOLIB
