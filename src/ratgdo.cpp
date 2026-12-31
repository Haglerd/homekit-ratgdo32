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

// ESP system includes
#ifdef ESP8266
#include <time.h>
#include <coredecls.h>
#include <user_interface.h>
#include <LittleFS.h>
#else
#include <esp_core_dump.h>
#include <esp_log.h>
#include <esp_heap_caps.h> // log-audit-010 follow-up: heap-watermark trigger
#include <ping/ping_sock.h>
#endif

// RATGDO project includes
#include "ratgdo.h"
#include "config.h"
#include "comms.h"
#include "homekit.h"
#include "web.h"
#include "led.h"
#include "provision.h"
#include "softAP.h"
#ifdef ESP8266
#include "wifi_8266.h"
#endif
#ifdef RATGDO32_DISCO
#include "vehicle.h"
#endif
#ifndef USE_GDOLIB
#include "drycontact.h"
#endif

// Logger tag
static const char *TAG = "ratgdo-main";

// Initialize GDO status
GarageDoor garage_door = {
    .pinModeObstructionSensor = false,
    .wallPanelEmulated = false,
    .active = false,
    .current_state = (GarageDoorCurrentState)0xFF,
    .target_state = (GarageDoorTargetState)0xFF,
    .obstructed = false,
    .has_motion_sensor = false,
#ifdef RATGDO32_DISCO
    .has_distance_sensor = false,
#endif
#ifndef USE_GDOLIB
    .motion_timer = 0,
#endif
    .motion = false,
    .light = false,
    .current_lock = (LockCurrentState)0xFF,
    .target_lock = (LockTargetState)0xFF,
    .openingsCount = 0,
    .batteryState = 0,
    .openDuration = 0,
    .closeDuration = 0,
    .ttcActive = 0,
    .builtInTTC = 0,
    .builtInTTCremaining = 0,
    .builtInTTChold = false,
};

// Some initialization is postponed until after we have an IP address
bool wifi_got_ip = false;

#ifndef ESP8266
// Captured at very early boot in setup() and re-emitted in the post-IP
// block below once syslog forwarding is live, so silent post-OTA
// reboots become attributable in Pi syslog. (log-audit-20260507-003)
static esp_reset_reason_t boot_reset_reason = ESP_RST_UNKNOWN;
#endif

// Track our memory usage
#ifdef ESP8266
#define SYSTEM_STACK_END_ADDRESS 0x3FFFC000
uint32_t free_sys_stack_at_boot = 0;
uint32_t free_sys_stack = (1024 * 1024);
uint32_t free_stack_at_boot = 0;
Ticker stackCheck = Ticker();
void stackCheckFn()
{
    static uint32_t lastAddr = 0xffffffff;
    register uint32_t stackAddress asm("a1");
    if (stackAddress < lastAddr)
    {
        lastAddr = stackAddress;
        free_sys_stack = stackAddress - SYSTEM_STACK_END_ADDRESS - CONT_STACKSIZE; // reduced by 4K because user (cont) stack overwrites bottom
    }
    return;
}
#endif
uint32_t free_heap_at_boot = 0;
uint32_t free_heap = (1024 * 1024);
uint32_t min_heap = (1024 * 1024);
#ifdef MMU_IRAM_HEAP
uint32_t free_iram_at_boot = 0;
uint32_t free_iram = (1024 * 1024);
uint32_t min_iram = (1024 * 1024);
#endif // MMU_IRAM_HEAP
#define MIN_FREE_HEAP (1024 * 4)
#define FREE_HEAP_CHECK_MS 1000

// Buffer to hold our status as JSON string
char *status_json = NULL;

// Forward declare functions
bool suspend_service_loop = false;
void service_timer_loop();

// support for changeing WiFi settings
#define WIFI_CONNECT_TIMEOUT (30 * 1000)
static _millis_t wifiConnectTimeout = 0;

#ifndef ESP8266
// on ESP8266 ping is implemented in wifi.cpp
// Written by the esp_ping callbacks (esp_ping task) and read or reset on
// loopTask, so always accessed through __atomic_* with acquire/release.
static bool ping_failure = false;
static bool ping_timed_out = false;
static bool ping_done = false; // session finished, loopTask has to delete it
static esp_ping_handle_t ping;
static void ping_start();
static void ping_stop();
#endif

/****************************************************************************
 * Initialize RATGDO
 */
void setup()
{
    free_heap_at_boot = ESP.getFreeHeap();
#ifdef ESP8266
    // Arduino memory optimization moves the user (cont) stack (4K in size) to overlap the bottom
    // of the system stack (16K in size) thereby reducing available system stack to 12K but
    // increasing the available memory heap by 4K.
    // Some system services may use more than 12K of stack. The WiFi Protected Setup (WPS) and
    // possibly WPA2-Enterprise authentication are suspected of requiring this, so the Arduino
    // optimization can be turned off with a call to..
    // disable_extra4k_at_link_time();
    // For RATGDO we can choose not to support WPS and enterprise authentication. And we need every
    // bit of memory for HomeKit and mDNS. So instead we will closely monitor both the user (cont)
    // and system stack
    free_stack_at_boot = ESP.getFreeContStack();
    stackCheckFn();
    free_sys_stack_at_boot = free_sys_stack;
    // Check system stack every 100ms
    stackCheck.attach_ms(100, stackCheckFn);
#else
    esp_core_dump_init();
#ifdef RATGDO32_DISCO
    tone(BEEPER_PIN, 1300, 500);
#endif
#endif // ESP32
    // led on during setup
    led.on();
    ESP_LOGI(TAG, "=== Starting RATGDO Homekit version %s", AUTO_VERSION);
#ifdef ESP8266
    ESP_LOGI(TAG, "%s", ESP.getFullVersion().c_str());
    ESP_LOGI(TAG, "Flash chip size 0x%X", ESP.getFlashChipSize());
    ESP_LOGI(TAG, "Flash chip mode 0x%X", ESP.getFlashChipMode());
    ESP_LOGI(TAG, "Flash chip speed 0x%X (%d MHz)", ESP.getFlashChipSpeed(), ESP.getFlashChipSpeed() / 1000000);
    ESP_LOGI(TAG, "Free heap at boot: %d", free_heap_at_boot);
#ifdef MMU_IRAM_HEAP
    ESP_LOGI(TAG, "Free IRAM at boot: %d", free_iram_at_boot);
#endif
    ESP_LOGI(TAG, "Free cont stack at boot: %d", free_stack_at_boot);
    ESP_LOGI(TAG, "Free system stack at boot: %d", free_sys_stack_at_boot);
    // Load users saved configuration (or set defaults)
    load_all_config_settings();
    // Now set log level to whatever user has requested
    logLevel = (esp_log_level_t)userConfig->getLogLevel();
    // Initialize crash count... which can persist over reboots
    crashCount = saveCrash.count();
    if (crashCount == 255)
    {
        saveCrash.clear();
        crashCount = 0;
    }
#else
    esp_reset_reason_t r = esp_reset_reason();
    boot_reset_reason = r;
    switch (r)
    {
    case ESP_RST_POWERON:
    case ESP_RST_PWR_GLITCH:
        ESP_LOGI(TAG, "System restart after power-on or power glitch: %d", r);
        // RTC memory does not survive power interruption. Initialize values.
        rebootTime = 0;
        crashTime = 0;
        crashCount = 0;
        break;
    default:
        ESP_LOGI(TAG, "System restart reason: %d", r);
        break;
    }

    // If there is a core dump image but no saved crash log, then set count to -1.
    if ((crashCount == 0) && (esp_core_dump_image_check() == ESP_OK))
        crashCount = -1;

    // Set log to info level so logging within load_all_config_settings() will display
    esp_log_level_set("*", ESP_LOG_INFO);
    // We will intercept calls to standard ESP_LOGx so we can route them through our logger
    esp_log_set_vprintf((vprintf_like_t)esp_log_hook);
    // Load users saved configuration (or set defaults)
    load_all_config_settings();
    // Now set log level to whatever user has requested
    esp_log_level_set("*", (esp_log_level_t)userConfig->getLogLevel());
#endif

    IRAM_START(TAG);
    // IRAM heap is used only for allocating globals, to leave as much regular heap
    // available during operations.  We need to carefully monitor useage so as not
    // to exceed available IRAM.  We can adjust the LOG_BUFFER_SIZE (in log.h) if we
    // need to make more space available for initialization.
    status_json = static_cast<char *>(malloc(STATUS_JSON_BUFFER_SIZE));
    if (!status_json)
    {
        ESP_LOGE(TAG, "Failed to allocated buffer for status JSON, size: %d", STATUS_JSON_BUFFER_SIZE);
        return;
    }
    ESP_LOGI(TAG, "Allocated buffer for status JSON, size: %d", STATUS_JSON_BUFFER_SIZE);
    IRAM_END(TAG);

    if (softAPmode)
    {
        start_soft_ap();
        setup_improv();
        return;
    }

    // We only reach here if not in softAPmode
    if (userConfig->getWifiChanged())
    {
        wifiConnectTimeout = _millis() + WIFI_CONNECT_TIMEOUT;
    }

    // Start by initializing Improv for WiFi provisioning by serial port
#ifdef ESP8266
    setup_improv();
#else
    if (userConfig->getEnableHomeSpanCLI())
        disable_improv();
    else
        setup_improv();
#endif

#ifndef USE_GDOLIB
    // Then initialize communication with the garage door and sensors
    // When using GDOLIB this is done in homekit.cpp callback. For unknown
    // reason, if we do it here then SoftwareSerial is not working. I suspect
    // it is to do with which FreeRTOS task it is started from, because we use
    // inter-task comms in s/w serial.
    setup_comms();
#endif
#ifdef RATGDO32_DISCO
    setup_vehicle();
#endif
#ifndef USE_GDOLIB
    setup_drycontact();
#endif

    // Finally initialize WiFi and HomeKit
#ifdef ESP8266
    // on ESP8266 we setup everything ourselves.
    wifi_connect();
#else
    // on ESP32 the HomeSpan library handles WiFi and has callbacks which we use to setup everything else.
    setup_homekit();
#endif
    ESP_LOGI(TAG, "=== WAITING for IP address before continuing initialization");
    // led to idle mode
    led.idle();
}

/****************************************************************************
 * Main loop
 */
void loop()
{
    static bool setup_after_IP_done = false;

    // Some initialization is postponed until after we have an IP address
    if (!setup_after_IP_done && __atomic_load_n(&wifi_got_ip, __ATOMIC_ACQUIRE) && !softAPmode)
    {
        if (strlen(userConfig->getTimeZone()) == 0)
        {
            // no timeZone set, try and find it automatically
            get_auto_timezone();
            // if successful this will have set the region and city, but not
            // the POSIX time zone code. That will be done by browser.
        }
#ifdef ESP8266
        // On ESP8266 we handle WiFi and HomeKit ourselves.  On ESP32 it is done by HomeSpan
        setup_homekit();
#endif
        // HTTP web server should be started after HomeKit because HomeKit initializes MDNS which we use in web setup
        setup_web();
        setup_after_IP_done = true;
        ESP_LOGI(TAG, "=== Initialization after IP address acquired complete");
        // Some additional logging so that they are sent to syslog (which only works after we have IP address)
#ifndef ESP8266
        // Re-emit reset reason captured at early boot. The early-init
        // ESP_LOGI fires before syslog forwarder is bound and never
        // reaches the Pi, so silent post-OTA reboots were unattributable.
        // (log-audit-20260507-003)
        ESP_LOGI(TAG, "System restart reason: %d", boot_reset_reason);
#endif
        ESP_LOGI(TAG, "Free heap at boot:  %d", free_heap_at_boot);
        ESP_LOGI(TAG, "Current free heap:  %d", ESP.getFreeHeap());
#ifdef MMU_IRAM_HEAP
        // Also track IRAM heap usage
        // IRAM heap is only allocated during initialization, so this should stabilize after setup.
        {
            HeapSelectIram ephemeral;
            ESP_LOGI(TAG, "Free IRAM at boot:  %d", free_iram_at_boot);
            ESP_LOGI(TAG, "Current free IRAM:  %d", ESP.getFreeHeap());
        }
#endif
#ifdef ESP8266
        ESP_LOGI(TAG, "Free cont stack at boot:    %d", free_stack_at_boot);
        ESP_LOGI(TAG, "Current minimum cont stack: %d", ESP.getFreeContStack());
        ESP_LOGI(TAG, "Free sys stack at boot:     %d", free_sys_stack_at_boot);
        ESP_LOGI(TAG, "Current minimum sys stack:  %d", free_sys_stack);
#endif
        if (doorControlType == 2)
        {
            ESP_LOGI(TAG, "Our ID code %lu (0x%02lX)", id_code, id_code);
            ESP_LOGI(TAG, "Our rolling code %lu (0x%02X)", rolling_code, rolling_code);
        }
        ESP_LOGI(TAG, "=== Initialization complete");
#ifdef RATGDO32_DISCO
        // beep on completing startup.
        static bool startupBeeped = false;
        if (!startupBeeped)
        {
            tone(BEEPER_PIN, 2000, 500);
            startupBeeped = true;
        }
#endif
        // v37: clear the message ring buffer once boot init is complete
        // so a steady-state crash captured later only contains post-init
        // context (no more 12 seconds of HomeKit service configuration,
        // mDNS service registration, and "Looking for security+ 1.0
        // DIGITAL wall panel" retries dragged into every crash log).
        // Early-boot crashes that fire BEFORE this point still preserve
        // the full boot trace — useful when the crash IS in init, which
        // is exactly the case for the v33-or-earlier "tiT mdns OOM"
        // crash documented in audit-notes.
        ratgdoLogger->clearMessageBuffer();
    }

    comms_loop();
#ifndef USE_GDOLIB
    drycontact_loop();
#endif
#ifdef ESP8266
    // On ESP8266 we handle WiFi and HomeKit ourselves
    wifi_loop();
    homekit_loop();
#endif
#ifdef RATGDO32_DISCO
    vehicle_loop();
#endif
    web_loop();
    improv_loop();
    soft_ap_loop();
    service_timer_loop();
}

/****************************************************************************
 * Service loop
 */
void service_timer_loop()
{
    _millis_t current_millis = _millis();
    static time_t lastSNTP = 0;
    static _millis_t lastLEDblink = 0;

    if (current_millis - lastLEDblink >= LED_BLINK_INTERVAL)
    {
        lastLEDblink = current_millis;
        // This gives a reassuring blink to show we're still alive and well.
        led.flash(250);
    }

    // v43 (audit W20): hoist SSE orphan-sweep + pendingRemove drain ABOVE
    // the OTA suspend gate so wedged-subscriber slots keep getting reaped
    // during a 30-second firmware upload. firmwareUpdateSub is stamped on
    // every successful chunk write (web.cpp around the OTA progress block)
    // so the orphan sweep never targets the active upload slot — only
    // OTHER stale slots. Force-close / auto-close drains stay BELOW the
    // gate (cheaper to delay 30s than the SSE socket holds).
    process_sse_heartbeats();
    sweep_sse_orphans();
    process_sse_pending_removes();

    if (suspend_service_loop)
        return;

#ifndef ESP8266
    // log-audit-010 follow-up: 1Hz heap-watermark check on loopTask. The
    // .83 adaptive sampler only re-evaluates cadence at the 180s slow-
    // mode tick — so a sub-180s dip (observed 2026-05-16: free heap
    // bottomed at 3424 B and recovered before the next 180s sample)
    // never arms fast mode. This catches the entry; the existing in-
    // callback block in homekit_health_log() still owns the trailing
    // 5-min hold + revert-to-slow logic. Gated by suspend_service_loop
    // above so it doesn't churn the ticker during OTA. ~100ns hot path
    // (one millis subtract); the heap reads only run once per second.
    static _millis_t lastHeapWatermarkCheckMs = 0;
    if ((uint64_t)(current_millis - lastHeapWatermarkCheckMs) >= 1000)
    {
        lastHeapWatermarkCheckMs = current_millis;
        uint32_t freeHeap = esp_get_free_heap_size();
        // maxBlock is observability-only — computed on demand, since the
        // helper only consumes it on the below-watermark (low-heap) path.
        uint32_t maxBlock = (freeHeap < HOMEKIT_HEALTH_HEAP_WATERMARK)
                                ? heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)
                                : 0;
        // Helper does the watermark comparison and is a no-op when the
        // heap is healthy or we're already in fast mode (with a hold-
        // timer refresh on the latter).
        homekit_health_arm_fast_mode_if_low(freeHeap, maxBlock);
        // log-audit-20260520-001: deferred-retry for Ticker arm failures.
        // Cheap steady-state: one volatile load + one branch.
        if (homekitHealthTicker_armFailed)
        {
            uint32_t retryMaxBlock = (freeHeap >= HOMEKIT_HEALTH_HEAP_WATERMARK)
                                     ? heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)
                                     : maxBlock;
            homekit_health_retry_arm_if_failed(freeHeap, retryMaxBlock);
        }
    }

#endif

    if ((rebootSeconds != 0) && (rebootSeconds < (uint32_t)(current_millis / 1000)))
    {
        // Reboot the system if we have reached time...
        ESP_LOGI(TAG, "Rebooting system as %lu seconds expired", rebootSeconds);
        sync_and_restart();
        return;
    }

    if (enableNTP && clockSet)
    {
        if (clockSet != lastSNTP)
        {
            lastSNTP = clockSet;
            ESP_LOGI(TAG, "Current System time: %s", timeString());
        }

        if (lastRebootAt == 0)
        {
            time_t timeNow = time(NULL);
            lastRebootAt = timeNow - (current_millis / 1000);
            ESP_LOGI(TAG, "System boot time:    %s", timeString(lastRebootAt));
            // Need to also set when last door open/close was
            if (userConfig->getDoorUpdateAt() != 0)
            {
                lastDoorUpdateAt = (_millis_t)(((time_t)userConfig->getDoorUpdateAt() - timeNow) * 1000LL) + current_millis;
                ESP_LOGI(TAG, "Last door update at: %s", timeString((time_t)userConfig->getDoorUpdateAt()));
            }
            if (userConfig->getDoorOpenAt() != 0)
            {
                lastDoorOpenAt = (_millis_t)(((time_t)userConfig->getDoorOpenAt() - timeNow) * 1000LL) + current_millis;
                ESP_LOGI(TAG, "Last door open at:   %s", timeString((time_t)userConfig->getDoorOpenAt()));
            }
            if (userConfig->getDoorCloseAt() != 0)
            {
                lastDoorCloseAt = (_millis_t)(((time_t)userConfig->getDoorCloseAt() - timeNow) * 1000LL) + current_millis;
                ESP_LOGI(TAG, "Last door close at:  %s", timeString((time_t)userConfig->getDoorCloseAt()));
            }
        }
    }

    // SSE drains hoisted ABOVE the suspend gate at v43 (audit W20) so they
    // keep running during OTA — see comment block before the gate above.
    // Drain deferred requests on loopTask so all Ticker manipulation +
    // ~750ms WiFi cycle + ~1-2s HomeSpan CLI commands are serialized
    // off esp_timer / WebServer task contexts.
    auto_close_drain_pending_reschedule();
    homekit_drain_pending_reconnect();
    force_close_drain_pending_arm();
    force_close_drain_pending_clear();
    homekit_drain_pending_mdns_refresh();
    homekit_drain_pending_state_dump();
    // v34 F7: drives the second half of the WiFi-reconnect cycle
    // ~250ms after the disconnect, without blocking loopTask.
    // v43 (audit W38): on the same tick that homekit_force_reconnect set
    // reconnectStage=1, this drain always bails — the elapsed-time gate
    // at homekit.cpp:1026 (`(uint32_t)_millis() - reconnectStageStartMs
    // < 250`) returns until ≥250ms have passed.
    homekit_drain_pending_reconnect_stage2();

    // Check heap
    static _millis_t last_heap_check = 0;
    if (current_millis - last_heap_check >= FREE_HEAP_CHECK_MS)
    {
        last_heap_check = current_millis;
        free_heap = ESP.getFreeHeap();
        if (free_heap < min_heap)
        {
            min_heap = free_heap;
            ESP_LOGD(TAG, "Free heap dropped to %d", min_heap);
        }
        // .91 (log-audit-20260525-001): the reboot check used to be nested
        // inside the `free_heap < min_heap` record-low gate, so once the
        // all-time minimum was set, a SUSTAINED sub-MIN_FREE_HEAP plateau
        // never reached sync_and_restart() — the device could sit starved
        // with no recovery. De-gated: any below-floor reading reboots.
        if (free_heap < MIN_FREE_HEAP)
        {
            ESP_LOGW(TAG, "Free heap dropped below %d, rebooting to maintain stability", MIN_FREE_HEAP);
            sync_and_restart();
        }

#ifdef MMU_IRAM_HEAP
        // Also track IRAM heap usage
        // IRAM heap is only allocated during initialization, so this should stabilize after setup.
        {
            HeapSelectIram ephemeral;
            free_iram = ESP.getFreeHeap();
            if (free_iram < min_iram)
            {
                min_iram = free_iram;
                ESP_LOGD(TAG, "Free IRAM heap dropped to %d", min_iram);
            }
        }
#endif // MMU_IRAM_HEAP
#ifdef ESP8266
        static uint32_t min_stack = (1024 * 1024);
        uint32_t free_stack = ESP.getFreeContStack();
        if (free_stack < min_stack)
        {
            min_stack = free_stack;
            ESP_LOGD(TAG, "Free cont stack dropped to %d", free_stack);
        }
        static uint32_t min_sys_stack = (1024 * 1024);
        if (free_sys_stack < min_sys_stack)
        {
            min_sys_stack = free_sys_stack;
            ESP_LOGD(TAG, "Free sys stack dropped to %d", free_sys_stack);
        }
#endif
    }

#ifndef ESP8266
    if ((wifiConnectTimeout > 0) && (current_millis > wifiConnectTimeout))
    {
        bool connected = (WiFi.status() == WL_CONNECTED);
        if (!connected)
        {
            ESP_LOGE(TAG, "30 seconds since WiFi settings change, failed to connect");
            userConfig->set(cfg_wifiPower, WIFI_POWER_MAX);
            userConfig->set(cfg_wifiPhyMode, 0);
            // TODO support WiFi TX Power & PhyMode... set changes immediately here
            // Now try and reconnect...
            wifiConnectTimeout = _millis() + WIFI_CONNECT_TIMEOUT;
            WiFi.reconnect();
        }
        else
        {
            ESP_LOGI(TAG, "30 seconds since WiFi settings change, successfully connected to access point");
            if (userConfig->getStaticIP())
            {
                ESP_LOGI(TAG, "Connected with static IP, test gateway IP reachable");
                ping_start();
            }
            wifiConnectTimeout = 0;
        }
        userConfig->set(cfg_wifiChanged, false);
    }

    if (__atomic_load_n(&ping_done, __ATOMIC_ACQUIRE))
    {
        __atomic_store_n(&ping_done, false, __ATOMIC_RELEASE); // reset, so we only come in here once
        // Success or failure, free the session's task and socket.
        ping_stop();
        if (__atomic_load_n(&ping_failure, __ATOMIC_ACQUIRE) && userConfig->getStaticIP())
        {
            // We timed out trying to ping gateway set by static IP, revert to DHCP
            ESP_LOGI(TAG, "Unable to ping Gateway, reset to DHCP to acquire IP address and reconnect");
            userConfig->set(cfg_staticIP, false);
            IPAddress ip;
            ip.fromString("0.0.0.0");
            WiFi.config(ip, ip, ip, ip);
            // Now try and reconnect...
            wifiConnectTimeout = _millis() + WIFI_CONNECT_TIMEOUT;
            WiFi.reconnect();
        }
    }
#endif
}

#ifndef ESP8266
/****************************************************************************
 * Functions to ping gateway to test network okay
 */
static void ping_success(esp_ping_handle_t hdl, void *args)
{
    uint8_t ttl;
    uint32_t seqno;
    uint32_t elapsed_time, recv_len;
    ip_addr_t target_addr;
    esp_ping_get_profile(hdl, ESP_PING_PROF_SEQNO, &seqno, sizeof(seqno));
    esp_ping_get_profile(hdl, ESP_PING_PROF_TTL, &ttl, sizeof(ttl));
    esp_ping_get_profile(hdl, ESP_PING_PROF_IPADDR, &target_addr, sizeof(target_addr));
    esp_ping_get_profile(hdl, ESP_PING_PROF_SIZE, &recv_len, sizeof(recv_len));
    esp_ping_get_profile(hdl, ESP_PING_PROF_TIMEGAP, &elapsed_time, sizeof(elapsed_time));
    IPAddress ip_addr((uint32_t)target_addr.u_addr.ip4.addr);
    ESP_LOGI(TAG, "Ping: %d bytes from %s icmp_seq=%d ttl=%d time=%dms",
             recv_len, ip_addr.toString().c_str(), seqno, ttl, elapsed_time);
    __atomic_store_n(&ping_timed_out, false, __ATOMIC_RELEASE);
}

static void ping_timeout(esp_ping_handle_t hdl, void *args)
{
    uint32_t seqno;
    ip_addr_t target_addr;
    esp_ping_get_profile(hdl, ESP_PING_PROF_SEQNO, &seqno, sizeof(seqno));
    esp_ping_get_profile(hdl, ESP_PING_PROF_IPADDR, &target_addr, sizeof(target_addr));
    IPAddress ip_addr((uint32_t)target_addr.u_addr.ip4.addr);
    ESP_LOGI(TAG, "Ping from %s icmp_seq=%d timeout", ip_addr.toString().c_str(), seqno);
    __atomic_store_n(&ping_timed_out, true, __ATOMIC_RELEASE);
}

static void ping_end(esp_ping_handle_t hdl, void *args)
{
    __atomic_store_n(&ping_failure, __atomic_load_n(&ping_timed_out, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    ESP_LOGI(TAG, "Ping end: %s", __atomic_load_n(&ping_failure, __ATOMIC_ACQUIRE) ? "failed" : "success");
    __atomic_store_n(&ping_done, true, __ATOMIC_RELEASE); // last: loopTask deletes the session on this
}

static void ping_start()
{
    ip_addr_t addr;
    esp_ping_config_t ping_config = ESP_PING_DEFAULT_CONFIG();
    WiFi.gatewayIP().to_ip_addr_t(&addr);
    ESP_LOGI(TAG, "Ping to: %s", WiFi.gatewayIP().toString().c_str());
    ping_config.target_addr = addr;
    ping_config.count = 2;

    esp_ping_callbacks_t cbs;
    cbs.on_ping_success = ping_success;
    cbs.on_ping_timeout = ping_timeout;
    cbs.on_ping_end = ping_end;
    cbs.cb_args = NULL;
    esp_err_t err = esp_ping_new_session(&ping_config, &cbs, &ping);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Gateway ping not started: %s", esp_err_to_name(err));
        return;
    }

    __atomic_store_n(&ping_done, false, __ATOMIC_RELEASE);
    __atomic_store_n(&ping_failure, false, __ATOMIC_RELEASE);
    __atomic_store_n(&ping_timed_out, false, __ATOMIC_RELEASE);
    esp_ping_start(ping);
}

static void ping_stop()
{
    esp_ping_stop(ping);
    esp_ping_delete_session(ping);
}
#endif
