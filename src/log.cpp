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
 *
 */

// C/C++ language includes
#include <stdint.h>
#include <new>  // std::nothrow for lazy-allocated WiFiUDP syslog

// Arduino includes
#include <WiFiUdp.h>
#ifndef ESP8266
#include <esp32-hal.h>
#include <esp_core_dump.h>
#include <esp_timer.h>  // esp_timer_get_time for log mutex wait instrumentation
#include <esp_heap_caps.h>  // v.92: heap_caps_get_largest_free_block in panic snapshot
#include <esp_rom_sys.h>    // v.92: esp_rom_printf in panic snapshot (panic-safe printf)
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>  // v.92: pcTaskGetName for the task that panicked
#include <lwip/opt.h>
#include <arch/sys_arch.h>  // sys_thread_tcpip(LWIP_CORE_LOCK_QUERY_HOLDER)
#endif

// RATGDO project includes
#include "ratgdo.h"
#include "config.h"
#include "utilities.h"
#include "web.h"
#include "instrumentation.h"

#ifndef ESP8266
// Protected by logMutex. Absolute count of bytes ever appended to msgBuffer,
// so a log download that releases the mutex between chunks can tell when newer
// messages have overwritten bytes it has not copied yet (upstream 83d9b1a).
static uint64_t logAppendBytes = 0;
#endif

// Logger tag
static const char *TAG = "ratgdo-logger";

// Construct the singleton object for logger access
LOG *LOG::instancePtr = new LOG();
LOG *ratgdoLogger = LOG::getInstance();

void logToSyslog(char *message);
bool syslogEn = false;
uint32_t syslogPort = 514;
char syslogIP[IP4ADDR_STRLEN_MAX] = "";
uint32_t syslogFacility = SYSLOG_LOCAL0;
// Lazy-allocated on first logToSyslog call when syslogEn=true. Saves
// ~200 B BSS in the default config (syslogEn=false ships out of the box).
static WiFiUDP *syslog = nullptr;
// v36 (audit V1+V2): protect the syslog lifetime + the
// WiFiUDP::beginPacket/print*/endPacket sequence with a mutex.
// Closes:
//   * V1 — use-after-free: task A mid-print, task B sets syslogEn=false,
//     task C frees the WiFiUDP, task A dereferences freed pointer.
//   * V2 — interleaved bytes: WiFiUDP isn't documented as thread-safe;
//     concurrent beginPacket/print/endPacket from two tasks corrupts
//     the in-flight datagram.
// ESP8266 path is single-task cooperative — mutex compiles to nothing
// there (TAKE_MUTEX/GIVE_MUTEX are already #defined to no-ops in
// the ESP8266 #ifdef block).
#ifndef ESP8266
static SemaphoreHandle_t syslogMutex = nullptr;
#endif
bool suppressSerialLog = false;
esp_log_level_t logLevel = ESP_LOG_VERBOSE;

#define SERIAL_PRINT(x)         \
    do                          \
    {                           \
        if (!suppressSerialLog) \
            Serial.print(x);    \
    } while (0)

// Allows us to intercept all ESP_LOGx() even outside our code.
void esp_log_hook(const char *fmt, va_list args)
{
#ifndef ESP8266
    // Serial.begin() / Serial.print() can block on UART driver locks. A task
    // that logs while holding the lwIP core lock must not wait on anything, so
    // go straight to the logger (which only tries its mutex in that case) or
    // to the ROM console (upstream e0bf453, d95a4f3).
    if (sys_thread_tcpip(LWIP_CORE_LOCK_QUERY_HOLDER))
    {
        if (ratgdoLogger)
            ratgdoLogger->logToBuffer(fmt, args);
        else if (!suppressSerialLog)
            esp_rom_vprintf(fmt, args);
        return;
    }
#endif
    if (!Serial)
    {
        // Before we can log anything, we need to initialize the serial port.
        Serial.begin(115200);
        while (!Serial)
            ; // Wait for serial port to open
        Serial.print("\n\n\n");
    }
    if (ratgdoLogger)
    {
        ratgdoLogger->logToBuffer(fmt, args);
    }
    else if (!suppressSerialLog)
    {
        // We should only ever come here if ratgdoLogger has not been constructed
        // which would only be in very early part of booting the system
        char buf[64];
        vsnprintf(buf, 64, fmt, args);
        Serial.print(buf);
    }
}

#ifdef ESP8266
// These are defined in the linker script, and filled in by the elf2bin.py util
extern "C" uint32_t __crc_len;
extern "C" uint32_t __crc_val;
// Keep track of number of times crashed
void crashCallback();
int32_t crashCount = 0;
EspSaveCrash saveCrash(1408, 1024, true, &crashCallback);
// ESP8266 is single core / single threaded, no mutex's.
#define TAKE_MUTEX()
#define GIVE_MUTEX()

void crashCallback()
{
    if (ratgdoLogger->msgBuffer && ratgdoLogger->logMessageFile)
    {
        ratgdoLogger->logMessageFile.truncate(0);
        ratgdoLogger->logMessageFile.seek(0, fs::SeekSet);
        ratgdoLogger->logMessageFile.print("\n");
        ratgdoLogger->logMessageFile.write(ESP.checkFlashCRC() ? "Flash CRC OK" : "Flash CRC BAD");
        ratgdoLogger->logMessageFile.print("\n");
        ratgdoLogger->printMessageLog(ratgdoLogger->logMessageFile, false);
        ratgdoLogger->logMessageFile.close();
    }
}

void logToBuffer_P(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    esp_log_hook(fmt, args);
    va_end(args);
}

#else
// There is 8KB of RTC memory that can be set to not initialize on restart.
// Data saved here will survive a crash and restart, but will not survive a power interruption.
typedef struct logSaveBuffer
{
    uint32_t wrapped;                                                   // two bytes
    uint32_t head;                                                      // two bytes
    char buffer[LOG_SAVE_BUFFER_SIZE - sizeof(wrapped) - sizeof(head)]; // sized so whole struct is LOG_SAVE_BUFFER_SIZE bytes
} logSaveBuffer;

RTC_NOINIT_ATTR logSaveBuffer rtcRebootLog;
RTC_NOINIT_ATTR logSaveBuffer rtcCrashLog;
RTC_NOINIT_ATTR time_t rebootTime;
RTC_NOINIT_ATTR _millis_t rebootUpTime;
RTC_NOINIT_ATTR time_t crashTime;
RTC_NOINIT_ATTR _millis_t crashUpTime;
RTC_NOINIT_ATTR int32_t crashCount;
RTC_NOINIT_ATTR char reasonString[64];
// v37: bumped from [16] to [32]. AUTO_VERSION at v36 is
// "v3.4.4-forceclose.36" = 20 chars + NUL → strlcpy(...sizeof=16)
// truncated it to "3.4.4-forceclos" in the rendered crash log header.
// 32 B fits "v3.4.4-forceclose.999" with headroom for any future
// suffix. Cost: +16 B in RTC_NOINIT (~0.2% of 8 KB region).
// Side effect: bumping a RTC_NOINIT field shifts subsequent field
// offsets. resetMagic lands at a new offset post-OTA, so the
// LOG::LOG() constructor sees `resetMagic != RESET_MAGIC` on first
// boot under v37 and runs the cold-init branch. Net: any v36-captured
// crash log is discarded on the v37 OTA boot. Acceptable for a
// hotfix — same effect as a power cycle.
RTC_NOINIT_ATTR char crashVersion[32];
RTC_NOINIT_ATTR volatile uint32_t resetMagic;
#define RESET_MAGIC 0xDEADBEEF // Thankyou google AI for the suggestion.

#define TAKE_MUTEX() xSemaphoreTakeRecursive(logMutex, portMAX_DELAY)
#define GIVE_MUTEX() xSemaphoreGiveRecursive(logMutex)
// v24: instrumentation — track maximum wait time on the log mutex per
// reset window. Climbing values pre-freeze are the smoking gun for the
// "subscriber wedged → SSE broadcast blocks → log mutex held → every
// other ESP_LOGx blocks" deadlock pattern that hit on 5/4. The
// homekit_health_log reads + zeros this every 180s. (Note: logMutex
// is a private member of class LOG so the timing has to be inlined
// at the take site rather than wrapped in a helper.)
volatile uint32_t logMtxMaxWaitMs = 0;

// v40 (audit W19): counter for syslog mutex timeouts. logToSyslog used to
// take the mutex with portMAX_DELAY, which would pile up every other
// logger task indefinitely if a wedged WiFi/UDP send (DNS SERVFAIL on
// stale syslog hostname, switch port flap) blocked the mutex holder.
// Now it bounded to 50ms; on timeout we increment this counter and
// drop the line. Failed sends count too. Reported in the diag-sse line.
volatile uint32_t syslogDrops = 0;

// v37: post-panic snapshot guard. The Arduino panic handler is invoked
// from the panic chain BEFORE the actual abort/restart, but other
// FreeRTOS tasks (lwIP `tiT`, mDNS, HomeSpan autoPoll) keep running on
// other cores and continue calling ESP_LOGx until the chip resets.
// Their late writes can land in `msgBuffer` AFTER `panic_handler`
// samples `crashUpTime` and starts memcpy'ing into `rtcCrashLog`,
// producing the user-visible "Server uptime: 16228 ms" header followed
// by buffer entries with timestamps later than 16.228s. Setting this
// flag at the END of panic_handler — and gating `logToBuffer`'s
// ring-buffer write on it — bounds the mismatch to AT MOST one
// in-flight line that already passed the check before the flag was
// set. Steady-state coherent display.
//
// Static — only consumed inside log.cpp (panic_handler, logToBuffer,
// clearMessageBuffer). Atomics match the codebase convention for
// shared cross-task flags (Finding C pattern in v32: forceCloseInProgress,
// reconnectHKRequested, autoCloseRescheduleRequested all use
// __atomic_store_n(__ATOMIC_RELEASE) / __atomic_load_n(__ATOMIC_ACQUIRE)).
// This flag is functionally similar — file-scope cross-core latch — so
// matching the convention costs nothing and avoids future-reviewer
// "wait, why is this one different?" friction.
static volatile bool panicSnapshotDone = false;

void panic_handler(arduino_panic_info_t *info, void *arg)
{
    // As precaution... reset UART pins as failing to do this could cause the door to open/close
    // gpio_reset_pin() enables the pull-up, and pin HIGH asserts the inverted bus,
    // so pull TX down as shutdown_comms() does (upstream 32bb101).
    gpio_reset_pin(UART_TX_PIN);
    gpio_pullup_dis(UART_TX_PIN);
    gpio_pulldown_en(UART_TX_PIN);
    gpio_reset_pin(UART_RX_PIN);

    // crashCount could be negative... indicating that there is a core dump image, but no saved crash log.
    // But now we are saving a crash log, so need to make sure it is positive.
    crashUpTime = _millis();
    crashCount = (crashCount < 0) ? 1 : crashCount + 1;
    crashTime = (clockSet) ? time(NULL) : 0;
    esp_rom_printf("Panic Handler, crash count %d\n", crashCount);
    size_t len = sizeof(rtcCrashLog.buffer);
    uint32_t end = (ratgdoLogger->msgBuffer->head + 1) % sizeof(ratgdoLogger->msgBuffer->buffer); // include the null terminator
    uint32_t start = (sizeof(ratgdoLogger->msgBuffer->buffer) + end - len) % sizeof(ratgdoLogger->msgBuffer->buffer);
    rtcCrashLog.wrapped = 0;
    rtcCrashLog.head = len - 1; // end of the buffer
    if (start >= ratgdoLogger->msgBuffer->head)
    {
        len = (sizeof(ratgdoLogger->msgBuffer->buffer) - start) * ratgdoLogger->msgBuffer->wrapped;
        memcpy(&rtcCrashLog.buffer[0], &ratgdoLogger->msgBuffer->buffer[start], len);
        memcpy(&rtcCrashLog.buffer[len], &ratgdoLogger->msgBuffer->buffer[0], end);
    }
    else
    {
        memcpy(&rtcCrashLog.buffer[0], &ratgdoLogger->msgBuffer->buffer[start], len);
    }
    strlcpy(reasonString, info->reason, sizeof(reasonString));
    strlcpy(crashVersion, AUTO_VERSION, sizeof(crashVersion));
#ifndef ESP8266
    // v.92: heap-at-panic snapshot. Investigating the .91 tiT-task
    // panic (log-audit-20260527-001 / #156): backtrace decoded to
    // `tiT -> sys_check_timeouts -> memp_malloc(MEMP_SYS_TIMEOUT)
    // returned NULL -> LWIP_ASSERT`. Arduino-esp32 lwIP is compiled
    // with MEMP_MEM_MALLOC=1 (lwipopts.h:105), so `memp_malloc` is
    // really `malloc(sizeof(sys_timeo))` from the regular heap —
    // meaning the assert IS a heap-OOM signal, just fired from the
    // lwIP task instead of loopTask's `web_loop`. We need to know
    // the heap state at the moment of crash to confirm the OOM
    // hypothesis vs alternatives (stack overflow into struct, alloc
    // from an interrupt context, etc.). esp_rom_printf is panic-safe
    // (no heap, no FreeRTOS, no flash cache). pcTaskGetName tells us
    // which task fired the panic — should be `tiT` for the
    // sys_check_timeouts class but could surface other heap-OOM
    // chains (e.g. mDNS, HomeSpan auto-poll).
    TaskHandle_t panicTask = xTaskGetCurrentTaskHandle();
    const char *panicTaskName = panicTask ? pcTaskGetName(panicTask) : "?";
    esp_rom_printf("heap-at-panic: task=%s free=%u max_block=%u min_ever=%u\n",
                   panicTaskName,
                   (unsigned)esp_get_free_heap_size(),
                   (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                   (unsigned)esp_get_minimum_free_heap_size());
#endif
    // v37: snapshot complete — block further writes to msgBuffer from
    // tasks that survived past the panic. UART (`SERIAL_PRINT`) still
    // works, so a serial-console observer keeps seeing post-panic
    // output. The captured rtcCrashLog now reflects state at the
    // moment crashUpTime was sampled, not "the moment + everything
    // that raced in during the snapshot copy." Release-store pairs
    // with the acquire-load in logToBuffer / clearMessageBuffer —
    // when a reader observes panicSnapshotDone=true it also observes
    // the completed memcpy + strlcpy state above.
    __atomic_store_n(&panicSnapshotDone, true, __ATOMIC_RELEASE);
}

#ifdef ESP32
#include "esp_task_wdt.h"
// Called from the TWDT interrupt, before the panic. ISR context:
// esp_rom_printf only — no ESP_LOGx, no heap, no FreeRTOS blocking calls.
extern "C" void esp_task_wdt_isr_user_handler(void)
{
    TaskHandle_t cur0 = xTaskGetCurrentTaskHandleForCore(0);
    TaskHandle_t cur1 = xTaskGetCurrentTaskHandleForCore(1);
    esp_rom_printf("TWDT ISR: running CPU0=%s CPU1=%s\n",
                   cur0 ? pcTaskGetName(cur0) : "?",
                   cur1 ? pcTaskGetName(cur1) : "?");
}
#endif

#endif

// Constructor for LOG class
LOG::LOG()
{
#ifdef ESP8266
    LittleFS.begin();
    IRAM_START(TAG);
    // IRAM heap is used only for allocating globals, to leave as much regular heap
    // available during operations.  We need to carefully monitor useage so as not
    // to exceed available IRAM.  We can adjust the LOG_BUFFER_SIZE (in log.h) if we
    // need to make more space available for initialization.
    msgBuffer = static_cast<logBuffer *>(malloc(sizeof(logBuffer)));
    lineBuffer = static_cast<char *>(malloc(LINE_BUFFER_SIZE));
    // Open logMessageFile so we don't have to later.
    logMessageFile = (LittleFS.exists(CRASH_LOG_MSG_FILE)) ? LittleFS.open(CRASH_LOG_MSG_FILE, "r+") : LittleFS.open(CRASH_LOG_MSG_FILE, "w+");
    IRAM_END(TAG);
#else
    if (resetMagic != RESET_MAGIC)
    {
        // Reboot after a hard restart (e.g. power cycle). Contents of RTC memory are undefined.
        resetMagic = RESET_MAGIC;
        crashCount = 0;
        crashUpTime = 0;
        crashTime = 0;
        rebootUpTime = 0;
        rebootTime = 0;
    }
    logMutex = xSemaphoreCreateRecursiveMutex();
    // v36 (audit V1+V2): mutex protects syslog object lifetime and the
    // WiFiUDP beginPacket/print*/endPacket sequence. Plain (non-recursive)
    // is sufficient — logToSyslog never re-enters itself.
    syslogMutex = xSemaphoreCreateMutex();
    msgBuffer = static_cast<logBuffer *>(malloc(sizeof(logBuffer)));
    lineBuffer = static_cast<char *>(malloc(LINE_BUFFER_SIZE));
    set_arduino_panic_handler(panic_handler, NULL);
#endif
    // Zero out the buffer... because if we crash and dump buffer before it fills
    // up, we want blank space not garbage!
    memset(msgBuffer->buffer, 0, sizeof(msgBuffer->buffer));
    msgBuffer->wrapped = 0;
    msgBuffer->head = 0;
}

#ifndef ESP8266
// Helpers for LOG::logToBuffer below. always_inline so the logging path keeps
// the same single stack frame it had when this code was written inline.

// v24 instrumented mutex take: record the max wait so a wedged
// SSE-subscriber-induced broadcast block shows in the periodic health log.
// CAS loop atomic-max — pairs with __atomic_exchange_n reader
// in homekit_health_log. Plain RMW raced both reader-vs-writer
// and writer-vs-writer. Diagnostic-only counter so __ATOMIC_RELAXED
// is sufficient.
static inline __attribute__((always_inline)) void note_log_mutex_wait(uint32_t mtxT0)
{
    uint32_t mtxDt = (uint32_t)(esp_timer_get_time() / 1000ULL) - mtxT0;
    uint32_t prev = __atomic_load_n(&logMtxMaxWaitMs, __ATOMIC_RELAXED);
    while (mtxDt > prev &&
           !__atomic_compare_exchange_n(&logMtxMaxWaitMs, &prev, mtxDt,
                                        false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
    {
        // prev was updated to the current value by the failed CAS;
        // re-test against the new reading and try again.
    }
}

// log-audit-005 (BOOT-OOM-MDNS recurrence) — REDUX FIX (.78):
// Some FreeRTOS tasks own the lwIP socket layer themselves; any
// code path that re-enters lwIP from inside their context
// (`socket()`, `sendto()`, `connect()`) self-deadlocks or asserts.
// The lwIP socket API forwards every call as a tcpip-message to
// `tcpip_thread` and waits for a reply; if the caller IS
// `tcpip_thread`, the wait is for itself → assert + panic.
//
// Reproduction (.77 device, ~30 min uptime, 2026-05-09 02:51-06:13):
// mDNS's `mdns_mem_calloc` fails to allocate a 176 B inbound packet
// buffer ("free heap: 136 bytes" at panic). mDNS calls
// `ESP_LOGE("mdns_networking", "Cannot allocate memory ...")` from
// inside its UDP receive callback dispatched on `tiT`. Our
// esp_log_vprintf hook catches it and calls `logToSyslog(outLine)`
// → `WiFiUDP::beginPacket` → `socket(AF_INET, SOCK_DGRAM, 0)` from
// inside `tcpip_thread` → `__assert_func` → panic.
//
// PR #105 (.71) "fixed" this with `xTaskGetHandle("tiT")` cached
// on first call. BROKEN: if the very first ESP_LOGx fires before
// the lwIP TCP/IP task is created (early boot), the cache stores
// `nullptr`. Subsequent calls FROM tiT then never match the
// cached `nullptr` (curTask is the real handle), so the gate
// never fires. The user's .77 device hit this ~13 times overnight.
//
// The redux fix uses `pcTaskGetName(curTask)` and string-compares.
// No caching to get wrong; pcTaskGetName is a TCB pointer-deref
// (~ns). Names checked: "tiT" (lwIP TCP/IP task), "tcpip_thread"
// (alternate lwIP name), "wifi" / "sys_evt" (WiFi + esp-netif
// event tasks), "mdns" (mDNS service task — owns its own RX path
// and asserts the same way under the OOM→ESP_LOGE→socket() chain).
//
// log-audit-006 (.78 recurrence): `.78` panicked once after ~10h46m
// uptime in task `mdns` at 0x4008EBBC, the same neighborhood as the
// `.77` `tiT` chain. mDNS's parser fired `ESP_LOGE` from inside its
// own service task (free heap 276 B) — `mdns` was not in the gated
// task set. Adding it here. Plus a heap-floor short-circuit below
// catches any future task we missed: when free heap is below the
// socket+UDP buffer minimum, `socket()` will fail-or-assert
// regardless of which task we're on.
static inline __attribute__((always_inline)) bool log_from_network_task(TaskHandle_t curTask)
{
    const char *taskName = curTask ? pcTaskGetName(curTask) : nullptr;
    return taskName != nullptr && (
        strcmp(taskName, "tiT")          == 0 ||
        strcmp(taskName, "tcpip_thread") == 0 ||
        strcmp(taskName, "wifi")         == 0 ||
        strcmp(taskName, "sys_evt")      == 0 ||
        strcmp(taskName, "mdns")         == 0
    );
}

// v31.2 audit F3: per-task recursion guard via a small CAS-protected
// table. v24's single `static volatile TaskHandle_t inFnTask` was a
// global slot — when task B's set wrote its handle, task A's guard
// was lost. If A then re-entered (another ESP_LOGx) while B was
// mid-broadcast, A's presence prevented B's recursion check from
// finding its own handle on the next broadcast → infinite-recursion
// vector through clientWriteEx's slow-write ESP_LOGW under exactly
// the load v24 was deployed to instrument. v31.2 gives each
// concurrent caller its own slot. Acquire/release ordering prevents
// reordering of the broadcast/syslog work around the slot writes.
// LOG_RECURSION_SLOTS = 8 is sized for loopTask + esp_timer +
// HomeSpan autoPoll + WiFi RX/TX + syslog + spares — more than any
// realistic concurrent-logger count on this device.
//
// v31.3 follow-up (audit F3 review): two-pass scan. Pass 1 walks
// every slot looking for our own handle (recursion); pass 2 only
// runs if pass 1 cleared, and claims the first empty slot. The
// single-pass interleaved version had a slot-leak bug: a recursing
// task would CAS-claim an empty slot in the early iterations,
// *then* find its own handle on a later slot and `return` without
// releasing the just-claimed slot. After enough recursions the
// entire 8-slot table was permanently held by stale claims and
// the originating task could never log again. No TOCTOU between
// the two passes — only the current task can install its own
// handle, so nothing else can transition slots into the
// "matches curTask" state in the gap.
static constexpr size_t LOG_RECURSION_SLOTS = 8;
static volatile TaskHandle_t inFnTaskTable[LOG_RECURSION_SLOTS] = {0};

// Returns the slot claimed for curTask, or -1 when the caller must skip the
// broadcast/syslog fan-out (recursion, or table exhausted). The caller
// releases the slot with a release-store of NULL when done.
static inline __attribute__((always_inline)) int claim_log_recursion_slot(TaskHandle_t curTask)
{
    // Pass 1: full-table recursion check. Must complete before any
    // claim — see v31.3 comment above.
    for (size_t i = 0; i < LOG_RECURSION_SLOTS; i++)
    {
        if (__atomic_load_n(&inFnTaskTable[i], __ATOMIC_ACQUIRE) == curTask)
        {
            // Recursion: this task is already inside the broadcast/syslog
            // block on a stack frame above us. Calling it again would
            // walk into the same code that just emitted this ESP_LOGx.
            return -1;
        }
    }

    // Pass 2: claim the first empty slot.
    int mySlot = -1;
    for (size_t i = 0; i < LOG_RECURSION_SLOTS; i++)
    {
        TaskHandle_t expected = NULL;
        if (__atomic_compare_exchange_n(&inFnTaskTable[i], &expected, curTask,
                                        false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        {
            mySlot = (int)i;
            break;
        }
    }
    // mySlot < 0: table exhausted (>8 concurrent loggers) — the caller drops
    // the fan-out silently rather than risk recursion. Extremely unlikely on
    // this device's task set.
    return mySlot;
}
#endif

void LOG::logToBuffer(const char *fmt, va_list args)
{
    // v37: post-panic gate. Once panic_handler has snapshotted
    // msgBuffer into rtcCrashLog, additional writes from other tasks
    // would corrupt or post-date the snapshot. Drop them silently —
    // panic_handler already used esp_rom_printf for its own status
    // line, so serial-console debuggers still see panic output.
    // SSE/syslog broadcast is irrelevant at this stage (chip is
    // about to reset). Cost: one atomic-load on every ESP_LOGx in
    // the normal path. Acquire-load pairs with the release-store in
    // panic_handler.
#ifndef ESP8266
    if (__atomic_load_n(&panicSnapshotDone, __ATOMIC_ACQUIRE)) return;
#endif
    // v24 instrumented mutex take — record max wait time so a wedged
    // SSE-subscriber-induced broadcast block becomes visible in the
    // periodic health log instead of disappearing into the deadlock.
#ifndef ESP8266
    uint32_t mtxT0 = (uint32_t)(esp_timer_get_time() / 1000ULL);
    // The lwIP core lock is not recursive. If this task holds it, waiting for
    // logMutex can deadlock against a logMutex holder that is itself waiting
    // for the core lock, so only try the mutex; on contention the line goes to
    // the ROM console and is dropped from the ring (upstream e0bf453, d95a4f3).
    const bool coreLocked = sys_thread_tcpip(LWIP_CORE_LOCK_QUERY_HOLDER);
    if (xSemaphoreTakeRecursive(logMutex, coreLocked ? 0 : portMAX_DELAY) != pdTRUE)
    {
        if (!suppressSerialLog)
            esp_rom_vprintf(fmt, args);
        return;
    }
#else
    TAKE_MUTEX();
#endif
#ifndef ESP8266
    note_log_mutex_wait(mtxT0);
#endif
    // parse the format string into lineBuffer
    vsnprintf(lineBuffer, LINE_BUFFER_SIZE, fmt, args);
    // If timestamp is wrapped in () and not [] then message is from one of the ESP_LOGx() functions.
    // Convert the milliseconds into HH:MM:SS.mmm so it is easier to read.
    if (strchr(lineBuffer, '(') - lineBuffer == 2)
    {
        char *numptr = &lineBuffer[3];
        char *endptr;
        uint32_t num = strtoll(numptr, &endptr, 10);
        const char *ts = toHHMMSSmmm(num);
        uint32_t timestrlen = strlen(ts);
        int32_t diff = timestrlen - (int32_t)(endptr - numptr);
        int32_t max = LINE_BUFFER_SIZE - ((int32_t)(endptr - lineBuffer) + diff);
        memmove(endptr + diff, endptr, max);
        memcpy(numptr, ts, timestrlen);
        // Make sure we always end in a newline/null... which can get missed if we truncated the log message
        lineBuffer[LINE_BUFFER_SIZE - 2] = '\n';
        lineBuffer[LINE_BUFFER_SIZE - 1] = 0;
    }

    //  print line to the serial port
#ifndef ESP8266
    if (coreLocked)
    {
        // Serial.print() can wait for a driver mutex or TX space; ROM printf cannot.
        if (!suppressSerialLog)
            esp_rom_printf("%s", lineBuffer);
    }
    else
#endif
        SERIAL_PRINT(lineBuffer);

    // copy the line into the message save buffer
    size_t len = strlen(lineBuffer);
    size_t available = sizeof(msgBuffer->buffer) - msgBuffer->head;
    memcpy(&msgBuffer->buffer[msgBuffer->head], lineBuffer, min(available, len));
    // Exact fills must wrap too, otherwise head == sizeof(buffer) and the null
    // terminator below lands one byte past the ring (upstream 6aab9bc).
    if (available <= len)
    {
        // we wrapped on the available buffer space
        msgBuffer->wrapped = 1;
        msgBuffer->head = len - available;
        memcpy(msgBuffer->buffer, &lineBuffer[available], msgBuffer->head);
    }
    else
    {
        msgBuffer->head += len;
    }
    msgBuffer->buffer[msgBuffer->head] = 0; // null terminate
#ifndef ESP8266
    logAppendBytes += len;
#endif

    // v24 root-cause fix for the silent-deadlock pattern observed on 5/4:
    // SSEBroadcastState writes synchronously to every SSE TCP subscriber.
    // If any subscriber's socket is wedged (laptop sleep, NAT timeout,
    // switch port flap), client.write blocks for unbounded time. While
    // the log mutex is held, EVERY other task that calls ESP_LOGx blocks
    // behind it — HTTP server, HomeSpan HAP task, comms, the works.
    // Result: silent freeze, no panic dump (deadlock not crash), HTTP
    // unreachable but lwIP still answers ICMP. Documented in audit
    // 2026-05-04 as the HIGH-likelihood cause.
    //
    // Fix: copy the formatted line out from under the mutex before
    // calling any blocking I/O. The recursion guard remains, gated on
    // task-handle so a different task entering during the broadcast
    // window doesn't get its own log silently dropped (the original
    // single bool guard would have done that once we released the mutex).
    // 256 B stack space per logger call. Fits comfortably in loopTask
    // (8 KB) and esp_timer (4 KB) stacks. NOT a thread_local — see
    // audit finding V4 (reverted F4 in v36) for OOM-abort rationale:
    // ESP-IDF GCC's thread_local for non-trivial-construct storage uses
    // emutls, which heap-allocates the TLS area on first access. Under
    // heap exhaustion (the exact scenario where the watchdog is firing
    // recovery logs), TLS alloc could fail and trigger
    // __cxa_throw_bad_alloc() → abort. Stack-local always succeeds.
    char outLine[LINE_BUFFER_SIZE];
    strncpy(outLine, lineBuffer, sizeof(outLine) - 1);
    outLine[sizeof(outLine) - 1] = '\0';
    GIVE_MUTEX();

#ifndef ESP8266
    // v43 (audit W21): the recursion-guard slot table uses ESP-IDF /
    // FreeRTOS APIs (`TaskHandle_t`, `xTaskGetCurrentTaskHandle`,
    // `__atomic_*` on `volatile TaskHandle_t`) unavailable on
    // Arduino-ESP8266 (NONOS-SDK, no FreeRTOS). Fork ships ESP32-only
    // today, but every other fork addition in this file is
    // `#ifndef ESP8266`-gated — match that convention. ESP8266
    // cooperative scheduling means a single task can't recurse into
    // itself across two distinct frames in the way the ESP32 case
    // guards against, so the ESP8266 branch can broadcast/syslog
    // directly with no recursion guard.
    TaskHandle_t curTask = xTaskGetCurrentTaskHandle();

    // Network fan-out gate; see log_from_network_task() for the history.
    const bool fromNetworkTask = log_from_network_task(curTask);
    // Defense-in-depth: even on a non-gated task, attempting to open
    // a UDP socket needs ~1 KB of heap for the lwIP control block +
    // pbuf. Below ~4 KB we're in the danger zone where `socket()` /
    // `sendto()` either return ENOMEM (cheap) or assert in a low-level
    // alloc path (panic). Drop the network fan-out; the line is in the
    // ring buffer above for /showlog observability.
    constexpr size_t SYSLOG_HEAP_FLOOR_BYTES = 4096;
    const bool heapStarved = esp_get_free_heap_size() < SYSLOG_HEAP_FLOOR_BYTES;
    // Belt-and-suspenders: ESP-IDF can route ISR-deferred logs through
    // us as well. Skip broadcast + syslog on those too.
    // coreLocked: socket()/sendto() from a task that already holds the
    // non-recursive lwIP core lock self-deadlocks, whatever the task is called.
    if (coreLocked || fromNetworkTask || heapStarved || xPortInIsrContext())
    {
        // Drop just the network fan-out; the line is already in the
        // on-device ring buffer (Serial + msgBuffer above) so we
        // keep observability without re-entering lwIP.
        return;
    }

    // Per-task recursion guard; see claim_log_recursion_slot().
    const int mySlot = claim_log_recursion_slot(curTask);
    if (mySlot < 0)
        return;

    SSEBroadcastState(outLine, LOG_MESSAGE);
    logToSyslog(outLine);

    __atomic_store_n(&inFnTaskTable[mySlot], (TaskHandle_t)NULL, __ATOMIC_RELEASE);
    return;
#else
    // ESP8266: cooperative scheduling — no recursion guard required.
    SSEBroadcastState(outLine, LOG_MESSAGE);
    logToSyslog(outLine);
    return;
#endif
}

void LOG::clearCrashLog()
{
#ifdef ESP8266
    saveCrash.clear();
#else
    esp_core_dump_image_erase();
#endif
    TAKE_MUTEX();
    crashCount = 0;
    GIVE_MUTEX();
}

// v37: invoked from setup() after initialization is fully complete.
// Pre-v37, a steady-state crash captured msgBuffer's contents going
// all the way back to the device's boot logs (HomeKit service
// configuration, WiFi connect chatter, mDNS service registration,
// initial GDO panel-detection retries). For a crash 5 minutes after
// boot, the operator wanted the LAST 5 minutes — not "the last
// 256 KB of ring buffer including 12 seconds of HomeKit init."
// Resetting the buffer at "boot complete" gives the crash log a
// clean post-init view.
//
// Early-boot crashes still preserve the full boot trace (this
// function hasn't been called yet at panic time), so debugging
// an init-time fault still has the relevant prefix.
//
// We DO take the log mutex briefly to ensure no logger is mid-write
// when we zero the buffer — the memset+head+wrapped reset must be
// atomic w.r.t. logToBuffer.
void LOG::clearMessageBuffer()
{
#ifndef ESP8266
    // Never re-arm the buffer after a panic snapshot has been taken —
    // panic_handler's rtcCrashLog dump is the authoritative record.
    // Acquire-load pairs with panic_handler's release-store.
    if (__atomic_load_n(&panicSnapshotDone, __ATOMIC_ACQUIRE)) return;
    TAKE_MUTEX();
#endif
    memset(msgBuffer->buffer, 0, sizeof(msgBuffer->buffer));
    msgBuffer->wrapped = 0;
    msgBuffer->head = 0;
#ifndef ESP8266
    // Invalidate any log download that is between chunks: its unread bytes are gone.
    logAppendBytes += sizeof(msgBuffer->buffer);
    GIVE_MUTEX();
#endif
}

#ifdef ESP8266
void LOG::printCrashLog(Print &outputDev)
{
    // We save data from crash EEPROM into a temp file so when we send to the
    // browser client we chunk it in smaller pieces.  This improves reliability
    // on slow network links avoiding watchdog timeouts
    if (crashCount > 0)
    {
        constexpr char CRASH_TEMP_FILE[] = "/crash_temp";
        File file = LittleFS.open(CRASH_TEMP_FILE, "w");
        file.truncate(0);
        file.seek(0, fs::SeekSet);
        saveCrash.print(file);
        ratgdoLogger->printSavedLog(logMessageFile, file, false);
        file.close();
        // Open temp file for reading and send it to client
        file = LittleFS.open(CRASH_TEMP_FILE, "r");
        ratgdoLogger->printSavedLog(file, outputDev, true);
        file.close();
    }
    else
    {
        outputDev.print("\n\nNo crash log available.\n");
    }
}

#else
void LOG::printCrashLog(Print &outputDev)
{
    // rtcCrashLog is written only by the panic handler, which then resets the
    // device. Snapshot the mutable metadata, then do the flash access and the
    // (possibly blocking) network output without holding the logger lock, so
    // other tasks can keep logging during a /crashlog download (upstream 83d9b1a).
    TAKE_MUTEX();
    const int32_t savedCrashCount = crashCount;
    const time_t savedCrashTime = crashTime;
    const _millis_t savedCrashUpTime = crashUpTime;
    // toHHMMSSmmm() returns a static buffer that logToBuffer() also writes
    // (under logMutex), so format it while we hold the lock.
    char crashUpStr[16];
    strlcpy(crashUpStr, toHHMMSSmmm(savedCrashUpTime), sizeof(crashUpStr));
    GIVE_MUTEX();
    if (savedCrashCount > 0)
    {
        if (savedCrashTime)
        {
            outputDev.printf("Server boot time: %llu (%s)\n", savedCrashTime - (savedCrashUpTime / 1000), timeString(savedCrashTime - (savedCrashUpTime / 1000)));
            outputDev.printf("Server crash time: %llu (%s)\n", savedCrashTime, timeString(savedCrashTime));
        }
        outputDev.printf("Server uptime: %llu ms (%s)\n", savedCrashUpTime, crashUpStr);
        outputDev.printf("Crash reason: %s\n", reasonString);
        outputDev.printf("Firmware version: %s\n\n", crashVersion);
        outputDev.flush();
        // head points to a zero (null terminator of previous log line) which we need to skip.
        size_t start = (rtcCrashLog.head + 1) % sizeof(rtcCrashLog.buffer);
        if (rtcCrashLog.wrapped != 0)
        {
            outputDev.write(&rtcCrashLog.buffer[start], sizeof(rtcCrashLog.buffer) - start);
        }
        outputDev.print(rtcCrashLog.buffer); // assumes null terminated
    }

    if (esp_core_dump_image_check() == ESP_OK)
    {
        esp_core_dump_summary_t *summary = static_cast<esp_core_dump_summary_t *>(malloc(sizeof(esp_core_dump_summary_t)));
        if (summary)
        {
            if (esp_core_dump_get_summary(summary) == ESP_OK)
            {
                if (savedCrashCount <= 0)
                    outputDev.print("No saved message log available.\n");

                outputDev.print("\n\n");
                outputDev.printf("Crash in task: %s, at address: 0x%08lX\n", summary->exc_task, summary->exc_pc);
                outputDev.print("Decode backtrace with this Linux command:\n\n");
                if (savedCrashCount > 0)
                    outputDev.printf("addr2line -p -f -C -e homekit-ratgdo32-v%s.elf \\\n", crashVersion);
                else
                    outputDev.print("addr2line -p -f -C -e firmware.elf \\\n");
                outputDev.print(" -a ");
                for (int i = 0; i < summary->exc_bt_info.depth; i++)
                {
                    outputDev.printf("0x%08lX ", summary->exc_bt_info.bt[i]);
                    if (((i + 1) % 6) == 0 && ((i + 1) < summary->exc_bt_info.depth))
                        outputDev.print("\\\n    ");
                }
                outputDev.print("\n\n");
                outputDev.print("Make sure that the ELF file matches the binary that crashed.\n");
            }
            free(summary);
        }
    }
    else
    {
        outputDev.print("\n\nNo core dump image available.\n");
    }
}

void LOG::saveMessageLog()
{
    ESP_LOGI(TAG, "Save message log buffer");
    TAKE_MUTEX();
    size_t len = sizeof(rtcRebootLog.buffer);
    uint32_t end = (msgBuffer->head + 1) % sizeof(msgBuffer->buffer); // include the null terminator
    uint32_t start = (sizeof(msgBuffer->buffer) + end - len) % sizeof(msgBuffer->buffer);
    rtcRebootLog.wrapped = 0;
    rtcRebootLog.head = len - 1; // end of the buffer
    if (start >= msgBuffer->head)
    {
        len = (sizeof(msgBuffer->buffer) - start) * msgBuffer->wrapped;
        memcpy(&rtcRebootLog.buffer[0], &msgBuffer->buffer[start], len);
        memcpy(&rtcRebootLog.buffer[len], &msgBuffer->buffer[0], end);
    }
    else
    {
        memcpy(&rtcRebootLog.buffer[0], &msgBuffer->buffer[start], len);
    }
    rebootTime = (clockSet) ? time(NULL) : 0;
    rebootUpTime = _millis();
    GIVE_MUTEX();
}
#endif

#ifdef ESP8266
void LOG::printSavedLog(File file, Print &outputDev, bool slow)
{
    SERIAL_PRINT("Send saved file.");
    if (file && file.size() > 0)
    {
        size_t num = LINE_BUFFER_SIZE;
        size_t count = 0;
        file.seek(0, fs::SeekSet);
        while (num == LINE_BUFFER_SIZE)
        {
            num = file.read(reinterpret_cast<uint8_t *>(lineBuffer), LINE_BUFFER_SIZE);
            // Progress dot dot dot
            SERIAL_PRINT(".");
            YIELD();
            outputDev.write(lineBuffer, num);
            if (slow && (count += num) > TCP_SND_BUF / 2)
            {
                // Don't risk filling the TCP Send Buffer
                // wait for it to empty with a flush.
                count = num;
                outputDev.flush();
            }
        }
        outputDev.print("\n");
        outputDev.flush();
    }
    SERIAL_PRINT("\n");
}
#endif

void LOG::printSavedLog(Print &outputDev)
{
#ifdef ESP8266
    return printSavedLog(logMessageFile, outputDev, true);
#else
    if (rebootUpTime != 0)
    {
        if (rebootTime)
        {
            outputDev.printf("Server boot time: %llu (%s)\n", rebootTime - (rebootUpTime / 1000), timeString(rebootTime - (rebootUpTime / 1000)));
            outputDev.printf("Server log time: %llu (%s)\n", rebootTime, timeString(rebootTime));
        }
        // toHHMMSSmmm() returns a static buffer that logToBuffer() also writes
        // (under logMutex), so format it while we hold the lock.
        char upTimeStr[16];
        TAKE_MUTEX();
        strlcpy(upTimeStr, toHHMMSSmmm((_millis_t)rebootUpTime), sizeof(upTimeStr));
        GIVE_MUTEX();
        outputDev.printf("Server uptime: %llu ms (%s)\n", rebootUpTime, upTimeStr);
        outputDev.println("Firmware version: " AUTO_VERSION);
        outputDev.flush();
        outputDev.print(rtcRebootLog.buffer);
    }
    else
    {
        outputDev.print("\nNo saved log available\n");
    }
#endif
}

void LOG::printMessageLog(Print &outputDev, bool slow)
{
#ifndef ESP8266
    // Stream the ring through a small stack chunk, holding logMutex only while
    // copying. Holding it across the whole network download blocked every task
    // that logs for as long as the client took to read (upstream 83d9b1a).
    uint64_t end = 0;  // absolute position one past the last byte to send
    uint64_t next = 0; // absolute position of the next byte to copy
    size_t index = 0;  // ring index matching next
    char chunk[256];
    size_t length = 0;
    // Call only with logMutex held; the stack chunk stays stable during I/O.
    auto copyChunk = [&]()
    {
        const size_t capacity = sizeof(msgBuffer->buffer);
        length = static_cast<size_t>(std::min<uint64_t>(sizeof(chunk), end - next));
        const size_t first = std::min(length, capacity - index);
        memcpy(chunk, msgBuffer->buffer + index, first);
        if (first < length)
            memcpy(chunk + first, msgBuffer->buffer, length - first);
        index = (index + length) % capacity;
        next += length;
    };
    TAKE_MUTEX();
    // toHHMMSSmmm() returns a static buffer that logToBuffer() also writes
    // (under logMutex), so format the uptime while we hold the lock.
    const int64_t upTime = (int64_t)_millis();
    char upTimeStr[16];
    strlcpy(upTimeStr, toHHMMSSmmm((_millis_t)upTime), sizeof(upTimeStr));
    if (msgBuffer)
    {
        end = logAppendBytes;
        const size_t capacity = sizeof(msgBuffer->buffer);
        // When wrapped, head points at the terminator of the newest line; the
        // oldest surviving byte is the one after it.
        const size_t saved = msgBuffer->wrapped ? capacity - 1 : msgBuffer->head;
        next = end - saved;
        index = msgBuffer->wrapped ? (msgBuffer->head + 1) % capacity : 0;
        if (next < end)
            copyChunk();
    }
    GIVE_MUTEX();
#else
    const int64_t upTime = (int64_t)_millis();
    const char *upTimeStr = toHHMMSSmmm((_millis_t)upTime);
#endif
    if (clockSet)
    {
        time_t now = time(NULL);
        outputDev.printf_P(PSTR("Server boot time: %llu (%s)\n"), lastRebootAt, timeString(lastRebootAt));
        outputDev.printf_P(PSTR("Server log time: %llu (%s)\n"), now, timeString(now));
    }
    outputDev.printf_P(PSTR("Server uptime: %llu ms (%s)\n"), upTime, upTimeStr);
    outputDev.println("Firmware version: " AUTO_VERSION);
    outputDev.printf_P(PSTR("Free heap: %d\n"), free_heap);
    outputDev.printf_P(PSTR("Minimum heap: %d\n"), min_heap);
    outputDev.flush();

#ifndef ESP8266
    SERIAL_PRINT("Send message log.");
    while (length)
    {
        YIELD();
        if (outputDev.write(reinterpret_cast<const uint8_t *>(chunk), length) != length)
            break; // client went away
        if (slow)
            outputDev.flush();

        bool overwritten = false;
        TAKE_MUTEX();
        length = 0;
        if (next < end)
        {
            // Unsigned distance; also true after clearMessageBuffer() bumps the counter.
            if (logAppendBytes - next > sizeof(msgBuffer->buffer) - 1)
                overwritten = true;
            else
                copyChunk();
        }
        GIVE_MUTEX();
        if (overwritten)
        {
            outputDev.print("\nLog truncated: newer messages overwrote unread log data.\n");
            break;
        }
    }
    outputDev.flush();
    SERIAL_PRINT("\n");
#else
    // Single threaded; keep the original output path.
    if (msgBuffer)
    {
        // +1 head points to a zero (null terminator of previous log line) which we need to skip.
        // +3 want to round up to multiple of 4
        size_t start = ((msgBuffer->head + 1 + 3) & ~0x03) % sizeof(msgBuffer->buffer);
        size_t len = sizeof(msgBuffer->buffer) - start;
        // On slow output devices (e.g. network), chunk up to protect against buffer overflow
        size_t CHUNK = (slow) ? TCP_SND_BUF / 2 : sizeof(msgBuffer->buffer);
        size_t chunk;
        SERIAL_PRINT("Send message log.");
        if (msgBuffer->wrapped != 0)
        {
            while (len)
            {
                chunk = std::min(len, CHUNK);
                // Progress dot dot dot
                SERIAL_PRINT(".");
                YIELD();
                outputDev.write(&msgBuffer->buffer[start], chunk);
                if (slow)
                    outputDev.flush();
                len -= chunk;
                start += chunk;
            }
        }
        start = 0;
        len = strlen(msgBuffer->buffer); // must be null terminated
        while (len)
        {
            chunk = std::min(len, CHUNK);
            // Progress dot dot dot
            SERIAL_PRINT(".");
            YIELD();
            outputDev.write(&msgBuffer->buffer[start], chunk);
            outputDev.flush();
            len -= chunk;
            start += chunk;
        }
        SERIAL_PRINT("\n");
    }
#endif
}

/****************************************************************************
 * Syslog
 */
#define SYSLOG_EMERGENCY 0
#define SYSLOG_ALERT 1
#define SYSLOG_CRIT 2
#define SYSLOG_ERROR 3
#define SYSLOG_WARN 4
#define SYSLOG_NOTICE 5
#define SYSLOG_INFO 6
#define SYSLOG_DEBUG 7
#define SYSLOG_NIL "-"
#define SYSLOG_BOM "\xEF\xBB\xBF"

void logToSyslog(char *message)
{
    // v36 (audit V1+V2): single mutex-guarded section, single exit via
    // `goto cleanup`. Every failure path falls through to the same
    // give-mutex point so the lock can't be leaked on any return.
    // Goto-cleanup pattern matches the precedent in comms.cpp:1658
    // (`readIn:` label).
#ifndef ESP8266
    if (!syslogMutex) return;  // pre-init defensive
    // v40 (audit W19): bounded mutex timeout instead of portMAX_DELAY.
    // A wedged UDP send (lwIP buffer pressure, syslog server unreachable)
    // would otherwise block every concurrent logger indefinitely. 50ms
    // is generous vs. typical sub-millisecond UDP send latency on LAN;
    // if drops climb in the diag log, the timeout can be tuned. The
    // V1+V2 critical section is unreachable on timeout (we return before
    // entering it) so the use-after-free / interleave properties from
    // v36 are preserved.
    if (xSemaphoreTake(syslogMutex, pdMS_TO_TICKS(50)) != pdTRUE)
    {
        __atomic_fetch_add(&syslogDrops, 1, __ATOMIC_RELAXED);
        return;
    }
#endif

    // Disabled OR WiFi down: free the lazy-allocated WiFiUDP if it
    // exists (V1 — must happen under the mutex so concurrent loggers
    // can't dereference the freed pointer mid-`syslog->print()`).
    if (!syslogEn || !WiFi.isConnected())
    {
        if (syslog && !syslogEn)
        {
            delete syslog;
            syslog = nullptr;
        }
        goto cleanup;
    }

    if (!syslog)
    {
        syslog = new (std::nothrow) WiFiUDP();
        if (!syslog) goto cleanup;  // alloc failed; skip silently
    }

    {
        uint8_t PRI = syslogFacility * 8;
        if (*message == '>')
            PRI += SYSLOG_INFO;
        else if (*message == '!')
            PRI += SYSLOG_ERROR;
        else if (*message == 'I')
            PRI += SYSLOG_INFO;
        else if (*message == 'E')
            PRI += SYSLOG_ERROR;
        else if (*message == 'W')
            PRI += SYSLOG_WARN;
        else if (*message == 'D')
            PRI += SYSLOG_DEBUG;
        else if (*message == 'V')
            PRI += SYSLOG_DEBUG;

        // Replace newline with null terminator
        strtok(message, "\n");
        strtok(message, "\r");

        // V2: WiFiUDP isn't thread-safe; the entire beginPacket → print*
        // → endPacket sequence runs under the same mutex so concurrent
        // tasks can't interleave bytes into one UDP datagram.
        syslog->beginPacket(syslogIP, syslogPort);
        // Use RFC5424 Format
        syslog->print("<");
        syslog->print(PRI);
        syslog->print(">1 ");
#if defined(USE_NTP_TIMESTAMP)
        syslog->print((enableNTP && clockSet) ? timeString(0, true) : SYSLOG_NIL);
#else
        syslog->print(SYSLOG_NIL); // Time - let the syslog server insert time
#endif
        syslog->print(" ");
        syslog->print(device_name_rfc952); // hostname
#ifdef ESP8266
        syslog->print(" ratgdo"); // application name
#else
        syslog->print(" ratgdo32"); // application name
#endif
        syslog->print(" " SYSLOG_NIL // process ID
                     " " SYSLOG_NIL // message ID
                     " " SYSLOG_NIL // structured data
#ifdef USE_UTF8_BOM
                     " " SYSLOG_BOM); // BOM - indicates UTF-8 encoding
#else
                     " "); // No BOM
#endif
        syslog->print(message); // message
        // 0 = not sent (seen as ENOMEM, #264). Counted, not retried, and not
        // logged here: that would recurse into this function.
        if (!syslog->endPacket())
            __atomic_fetch_add(&syslogDrops, 1, __ATOMIC_RELAXED);
    }

cleanup:
#ifndef ESP8266
    xSemaphoreGive(syslogMutex);
#endif
    return;
}
