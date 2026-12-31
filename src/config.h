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
 * Haglerd...          https://github.com/Haglerd  (2025-26: forceClose + auto-close-timer settings storage)
 *
 */
#pragma once

// C/C++ language includes
#include <variant>
#include <string>
#include <map>

// Arduino includes
#include <Print.h>

// ESP system includes
#ifndef ESP8266
#include <nvs.h>
#endif

// RATGDO project includes
// none

// Globals, for easy access...

#ifdef ESP8266
#define WIFI_POWER_MAX 20
#else
// TODO support WiFi TX Power... adjust max value if necessary (on ESP32 const are defined)
#define WIFI_POWER_MAX 20
#endif

#ifndef ESP8266
// on ESP8266 these are defined in homekit_decl.h
#define DEVICE_NAME_SIZE 32
extern char device_name[DEVICE_NAME_SIZE];
extern char device_name_rfc952[DEVICE_NAME_SIZE];
#endif
extern char default_device_name[DEVICE_NAME_SIZE];

// Define all the user setting keys as consts so we don't repeat strings
// throughout the code... and compiler will pick up any typos for us.
// const char cfg_deviceName[] PROGMEM = "deviceName";
// On ESP32 these are saved to NVRAM, on ESP8266 we will save to a file.
// NOTE... truncated to 15 chars when saving to NVRAM !!!
constexpr char cfg_deviceName[] PROGMEM = "deviceName";
constexpr char cfg_wifiChanged[] PROGMEM = "wifiChanged";
constexpr char cfg_wifiPower[] PROGMEM = "wifiPower";
constexpr char cfg_wifiPhyMode[] PROGMEM = "wifiPhyMode";
constexpr char cfg_staticIP[] PROGMEM = "staticIP";
constexpr char cfg_localIP[] PROGMEM = "localIP";
constexpr char cfg_subnetMask[] PROGMEM = "subnetMask";
constexpr char cfg_gatewayIP[] PROGMEM = "gatewayIP";
constexpr char cfg_nameserverIP[] PROGMEM = "nameserverIP";
constexpr char cfg_passwordRequired[] PROGMEM = "passwordRequired";
constexpr char cfg_wwwUsername[] PROGMEM = "wwwUsername";
constexpr char cfg_wwwCredentials[] PROGMEM = "wwwCredentials";
constexpr char cfg_GDOSecurityType[] PROGMEM = "GDOSecurityType";
constexpr char cfg_TTCseconds[] PROGMEM = "TTCseconds";
constexpr char cfg_TTClight[] PROGMEM = "TTClight";
constexpr char cfg_rebootSeconds[] PROGMEM = "rebootSeconds";
constexpr char cfg_LEDidle[] PROGMEM = "LEDidle";
constexpr char cfg_motionTriggers[] PROGMEM = "motionTriggers";
constexpr char cfg_enableNTP[] PROGMEM = "enableNTP";
constexpr char cfg_ntpServer[] PROGMEM = "ntpServer";
constexpr char cfg_doorUpdateAt[] PROGMEM = "doorUpdateAt";
constexpr char cfg_doorOpenAt[] PROGMEM = "doorOpenAt";
constexpr char cfg_doorCloseAt[] PROGMEM = "doorCloseAt";
constexpr char cfg_timeZone[] PROGMEM = "timeZone";
constexpr char cfg_softAPmode[] PROGMEM = "softAPmode";
constexpr char cfg_syslogEn[] PROGMEM = "syslogEn";
constexpr char cfg_syslogIP[] PROGMEM = "syslogIP";
constexpr char cfg_syslogPort[] PROGMEM = "syslogPort";
constexpr char cfg_syslogFacility[] PROGMEM = "syslogFacility";
constexpr char cfg_logLevel[] PROGMEM = "logLevel";
constexpr char cfg_dcOpenClose[] PROGMEM = "dcOpenClose";
constexpr char cfg_dcBypassTTC[] PROGMEM = "dcBypassTTC";
constexpr char cfg_useToggle[] PROGMEM = "useToggle";
constexpr char cfg_reverseOnStop[] PROGMEM = "reverseOnStop";
constexpr char cfg_dcDebounceDuration[] PROGMEM = "dcDebounceDuration";
constexpr char cfg_useSWserial[] PROGMEM = "useSWserial";
constexpr char cfg_obstFromStatus[] PROGMEM = "obstFromStatus";
constexpr char cfg_builtInTTC[] PROGMEM = "builtInTTC";
// Auto-close (fork addition): firmware-side safety timer that fires
// force-close if the door has been Open longer than autoCloseMinutes
// AND the current local time is within [autoCloseStartMinutes,
// autoCloseEndMinutes) (both stored as minute-of-day, 0..1439).
// Window wraps across midnight when start > end (e.g. 1320..360 =
// 22:00-06:00). If autoCloseIgnoreWindow is true the window check
// is skipped entirely. One-shot per Open cycle.
constexpr char cfg_autoClose[] PROGMEM = "autoClose";
constexpr char cfg_autoCloseMinutes[] PROGMEM = "autoCloseMinutes";
constexpr char cfg_autoCloseStartMinutes[] PROGMEM = "autoCloseStartMinutes";
constexpr char cfg_autoCloseEndMinutes[] PROGMEM = "autoCloseEndMinutes";
constexpr char cfg_autoCloseIgnoreWindow[] PROGMEM = "autoCloseIgnoreWindow";
// HomeKit watchdog (fork addition): observes seconds-since-last HAP read
// and (if enabled) takes recovery action when iOS goes silent past the
// trigger threshold. Hint thresholds always log into syslog regardless
// of the enabled flag — they let the user observe real-world idle gaps
// before opting in to auto-recover.
//   hkAutoRecover         bool : run mDNS-refresh + WiFi-cycle when stale
//   hkAutoRecoverSecs     int  : seconds-without-HAP-read trigger
//   hkHintQuietSecs       int  : level-1 "extended idle" hint threshold
//   hkHintStaleSecs       int  : level-2 "possibly stale" hint threshold
//   hkHintLikelyNRSecs    int  : level-3 "likely No Response" hint threshold
constexpr char cfg_hkAutoRecover[] PROGMEM = "hkAutoRecover";
constexpr char cfg_hkAutoRecoverSecs[] PROGMEM = "hkAutoRecoverSecs";
constexpr char cfg_hkHintQuietSecs[] PROGMEM = "hkHintQuietSecs";
constexpr char cfg_hkHintStaleSecs[] PROGMEM = "hkHintStaleSecs";
constexpr char cfg_hkHintLikelyNRSecs[] PROGMEM = "hkHintLikelyNRSecs";
// v34: gate the periodic 180s diagnostic state-dump lines + post-action
// narration behind a user toggle. Default OFF — quieter syslog, better
// crash-log preservation (16 KB ring wraps every ~80 min of normal
// operation; quiet watchdog preserves much more pre-crash context).
// Event-occurred lines (auto-recover, hint-level transitions, pair
// state changes, WiFi disconnects) stay unconditional regardless.
constexpr char cfg_hkVerboseLogs[] PROGMEM = "hkVerboseLogs";

// v43 (audit W27): single source of truth for auto-close + watchdog
// scalar bounds + defaults. Pre-v43 these were sprinkled across
// config.cpp (defaults), comms.cpp (cache initializers), and web.cpp
// (the /setgdo clamp block). Bumping any one bound required touching
// 3-4 files in lockstep.
//
// Frontend mirrors: the matching values appear (literally) in
//   src/www/index.html      — `min`/`max`/`value` attributes for the
//                             auto-close + watchdog form inputs (see
//                             #autoCloseMinutes, #autoCloseStartMinutes,
//                             #autoCloseEndMinutes, #hkAutoRecoverSecs,
//                             #hkHintQuietSecs, #hkHintStaleSecs,
//                             #hkHintLikelyNRSecs).
//   src/www/functions.js    — clamp + default fallbacks in
//                             saveSettings / setElementsFromStatus.
// JavaScript/HTML have no codegen pipeline that imports C++ constexpr,
// so they intentionally stay literal. Treat C++ constants here as the
// canonical source-of-truth: bump the C++ constant first, then mirror
// into index.html + functions.js. CI doesn't enforce the link.
constexpr uint32_t AUTO_CLOSE_DEFAULT_START_MIN = 1320;  // 22:00 (default window start, minute-of-day)
constexpr uint32_t AUTO_CLOSE_DEFAULT_END_MIN   = 360;   // 06:00 (default window end, minute-of-day)
constexpr uint32_t AUTO_CLOSE_MAX_MINUTES       = 720;   // /setgdo upper bound for autoCloseMinutes
constexpr uint32_t AUTO_CLOSE_MAX_TOD_MIN       = 1439;  // /setgdo upper bound for start/end (1440 - 1)
constexpr uint32_t HK_WATCHDOG_MIN_SECS         = 60;    // /setgdo lower bound for all four hk*Secs keys
constexpr uint32_t HK_WATCHDOG_MAX_SECS         = 7200;  // /setgdo upper bound for all four hk*Secs keys
// Force-close press-hold bounds (ms). The /setgdo clamp uses MIN/MAX for
// forceCloseHoldMs; functions.js mirrors all three for forceCloseHoldMs and
// forceCloseHoldMsSingle. comms.cpp's runtime clamps still carry the same
// numbers as literals.
constexpr uint32_t FORCE_CLOSE_HOLD_MS_MIN        = 1000;  // per-press and single-hold lower bound
constexpr uint32_t FORCE_CLOSE_HOLD_MS_MAX        = 10000; // 2-attempt per-press upper bound
constexpr uint32_t FORCE_CLOSE_HOLD_MS_SINGLE_MAX = 15000; // single continuous hold upper bound
constexpr uint32_t FORCE_CLOSE_HOLD_MS_DEFAULT        = 3500; // 2-attempt per-press default
constexpr uint32_t FORCE_CLOSE_HOLD_MS_SINGLE_DEFAULT = 7000; // single continuous hold default
#ifdef ESP8266
// On ESP8266 we save user config to a file in LittleFS
constexpr char cfg_configFile[] PROGMEM = "user_config";
#else
constexpr char cfg_vehicleThreshold[] PROGMEM = "vehicleThreshold";
constexpr char cfg_vehicleHomeKit[] PROGMEM = "vehicleHomeKit";
constexpr char cfg_vehicleOccupancyHomeKit[] PROGMEM = "vehicleOccupancyHomeKit";
constexpr char cfg_vehicleArrivingHomeKit[] PROGMEM = "vehicleArrivingHomeKit";
constexpr char cfg_vehicleDepartingHomeKit[] PROGMEM = "vehicleDepartingHomeKit";
constexpr char cfg_laserEnabled[] PROGMEM = "laserEnabled";
constexpr char cfg_laserHomeKit[] PROGMEM = "laserHomeKit";
constexpr char cfg_assistDuration[] PROGMEM = "assistDuration";
constexpr char cfg_TTCsound[] PROGMEM = "TTCsound";
constexpr char cfg_occupancyDuration[] PROGMEM = "occupancyDuration";
constexpr char cfg_enableIPv6[] PROGMEM = "enableIPv6";
constexpr char cfg_homespanCLI[] PROGMEM = "homespanCLI";
constexpr char cfg_lightHomeKit[] PROGMEM = "lightHomeKit";
constexpr char cfg_motionHomeKit[] PROGMEM = "motionHomeKit";
// HK-FC (fork addition, ESP32-only): optional second GarageDoorOpener
// HomeKit accessory whose Open mirrors normal door open and whose
// Close fires door_command_force_close(forceCloseHoldMs). Default OFF
// — users see no behaviour change unless they enable it. Once stable,
// enables deprecation of the homebridge-ratgdo-forceclose plugin
// (which talks to the existing forceClose=<ms> POST endpoint, kept
// preserved for backward compatibility).
//
// forceCloseHoldMs is the press-hold duration in milliseconds. Clamped
// in /setgdo to [FORCE_CLOSE_HOLD_MS_MIN, FORCE_CLOSE_HOLD_MS_MAX]
// (1000-10000, see above). Default 3500 matches the existing homebridge
// plugin and door_command_force_close's default fallback.
constexpr char cfg_forceCloseHomeKit[] PROGMEM = "forceCloseHomeKit";
// 2-attempt mechanic uses cfg_forceCloseHoldMs (per-press hold; total
// = 2× this + 1500 ms gap). Default 3500 — preserves legacy behaviour.
constexpr char cfg_forceCloseHoldMs[]  PROGMEM = "forceCloseHoldMs";
// HK-FC press-and-hold mechanic (fork addition, ESP32-only).
// Default OFF: 2-attempt sequence (press 3.5s → release → 1.5s gap →
// press 3.5s → release) — uses forceCloseHoldMs above.
// When ON: single continuous press hold for forceCloseHoldMsSingle,
// mimicking a human holding the wall button (override-photo-eye
// pattern on Sec+1.0). The two mechanics need different durations
// (~3500 per-press vs ~7000 total continuous) so they have separate
// fields — flipping the checkbox keeps both values intact.
constexpr char cfg_forceCloseSingleHold[]   PROGMEM = "forceCloseSingleHold";
constexpr char cfg_forceCloseHoldMsSingle[] PROGMEM = "forceCloseHoldMsSingle";
#endif

constexpr char nvram_id_code[] PROGMEM = "id_code";
constexpr char nvram_rolling[] PROGMEM = "rolling";
constexpr char nvram_has_motion[] PROGMEM = "has_motion";
constexpr char nvram_open_history[] PROGMEM = "open_history";
constexpr char nvram_close_history[] PROGMEM = "close_history";
#ifndef ESP8266
constexpr char nvram_ratgdo_pw[] PROGMEM = "ratgdo_pw";
constexpr char nvram_has_distance[] PROGMEM = "has_distance";
#endif

struct configStr
{
    size_t max;
    char *str;
};

struct configSetting
{
    bool reboot;
    bool wifiChanged;
    std::variant<bool, int, configStr> value;
    bool (*fn)(const std::string &key, const char *value, configSetting *actions);
};

// Helper function to apply timezone configuration with NTP server
void applyTimezoneWithNTP(const char *ntpServer);

class userSettings
{
private:
    std::map<std::string, configSetting> settings;
    static userSettings *instancePtr;
    userSettings();
    void toFile(Print &file);
#ifndef ESP8266
    SemaphoreHandle_t mutex;
    // W42 (deferred): close the torn-read race in the string getters.
    // get() returns a copy of the variant under the mutex, but the
    // string getters then deref the live configStr.str pointer AFTER
    // the lock is released — a concurrent set(key, const char*) does
    // strlcpy() into that same live buffer, so a reader could observe a
    // half-overwritten string. Latent today (all readers run on
    // loopTask) but future-proofed here.
    //
    // getStr() snapshots the live string into a STABLE PER-KEY slot
    // while holding the mutex, then returns the slot pointer. Per-key
    // (not one shared slot) so two readers of DIFFERENT keys never
    // tear each other; the slot stays valid until at least the next
    // getStr() for that same key. Slots are lazily allocated, sized to
    // each key's configured max (~292 B total across the 10 string
    // keys). ESP8266 is exempt entirely (see config.cpp): single-
    // threaded, no race, and its tight heap must not pay for snapshots.
    std::map<std::string, char *> strSnapshots;
    const char *getStr(const std::string &key);
#else
    // ESP8266: single-threaded, no mutex, no race. Return the live
    // pointer with zero extra storage.
    const char *getStr(const std::string &key);
#endif

public:
    userSettings(const userSettings &obj) = delete;
    static userSettings *getInstance() { return instancePtr; }

    bool contains(const std::string &key);
    bool set(const std::string &key, const bool value);
    bool set(const std::string &key, const int value);
    bool set(const std::string &key, const char *value);
    std::variant<bool, int, configStr> get(const std::string &key);
    configSetting getDetail(const std::string &key);
    void save();
    void load();
#ifdef ESP8266
    void erase();
    // on ESP32 every "set" saves the value to NVRAM
    // on ESP8266 we must call save() to save all user config values into a file.
#define ESP8266_SAVE_CONFIG() userConfig->save()
#else
#define ESP8266_SAVE_CONFIG()
#endif

    const char *getDeviceName() { return getStr(cfg_deviceName); };
    bool getWifiChanged() { return std::get<bool>(get(cfg_wifiChanged)); };
    uint32_t getWifiPower() { return std::get<int>(get(cfg_wifiPower)); };
    uint32_t getWifiPhyMode() { return std::get<int>(get(cfg_wifiPhyMode)); };
    bool getStaticIP() { return std::get<bool>(get(cfg_staticIP)); };
    const char *getLocalIP() { return getStr(cfg_localIP); };
    const char *getSubnetMask() { return getStr(cfg_subnetMask); };
    const char *getGatewayIP() { return getStr(cfg_gatewayIP); };
    const char *getNameserverIP() { return getStr(cfg_nameserverIP); };
    bool getPasswordRequired() { return std::get<bool>(get(cfg_passwordRequired)); };
    const char *getwwwUsername() { return getStr(cfg_wwwUsername); };
    const char *getwwwCredentials() { return getStr(cfg_wwwCredentials); };
    uint32_t getGDOSecurityType() { return std::get<int>(get(cfg_GDOSecurityType)); };
    uint32_t getTTCseconds() { return std::get<int>(get(cfg_TTCseconds)); };
    bool getTTClight() { return std::get<bool>(get(cfg_TTClight)); };
    uint32_t getRebootSeconds() { return std::get<int>(get(cfg_rebootSeconds)); };
    uint32_t getLEDidle() { return std::get<int>(get(cfg_LEDidle)); };
    uint32_t getMotionTriggers() { return std::get<int>(get(cfg_motionTriggers)); };
    bool getEnableNTP() { return std::get<bool>(get(cfg_enableNTP)); };
    const char *getNTPServer() { return getStr(cfg_ntpServer); };
    uint32_t getDoorUpdateAt() { return std::get<int>(get(cfg_doorUpdateAt)); };
    uint32_t getDoorOpenAt() { return std::get<int>(get(cfg_doorOpenAt)); };
    uint32_t getDoorCloseAt() { return std::get<int>(get(cfg_doorCloseAt)); };
    const char *getTimeZone() { return getStr(cfg_timeZone); };
    bool getSoftAPmode() { return std::get<bool>(get(cfg_softAPmode)); };
    bool getSyslogEn() { return std::get<bool>(get(cfg_syslogEn)); };
    const char *getSyslogIP() { return getStr(cfg_syslogIP); };
    uint32_t getSyslogPort() { return std::get<int>(get(cfg_syslogPort)); };
    uint32_t getSyslogFacility() { return std::get<int>(get(cfg_syslogFacility)); };
    uint32_t getLogLevel() { return std::get<int>(get(cfg_logLevel)); };
    bool getDCOpenClose() { return std::get<bool>(get(cfg_dcOpenClose)); };
    bool getDCBypassTTC() { return std::get<bool>(get(cfg_dcBypassTTC)); };
    bool getUseToggle() { return std::get<bool>(get(cfg_useToggle)); };
    bool getReverseOnStop() { return std::get<bool>(get(cfg_reverseOnStop)); };
    uint32_t getDCDebounceDuration() { return std::get<int>(get(cfg_dcDebounceDuration)); };
    bool getObstFromStatus() { return std::get<bool>(get(cfg_obstFromStatus)); };
    uint32_t getBuiltInTTC() { return std::get<int>(get(cfg_builtInTTC)); };
    bool getAutoClose() { return std::get<bool>(get(cfg_autoClose)); };
    uint32_t getAutoCloseMinutes() { return std::get<int>(get(cfg_autoCloseMinutes)); };
    uint32_t getAutoCloseStartMinutes() { return std::get<int>(get(cfg_autoCloseStartMinutes)); };
    uint32_t getAutoCloseEndMinutes() { return std::get<int>(get(cfg_autoCloseEndMinutes)); };
    bool getAutoCloseIgnoreWindow() { return std::get<bool>(get(cfg_autoCloseIgnoreWindow)); };
    bool getHKAutoRecover() { return std::get<bool>(get(cfg_hkAutoRecover)); };
    uint32_t getHKAutoRecoverSecs() { return std::get<int>(get(cfg_hkAutoRecoverSecs)); };
    uint32_t getHKHintQuietSecs() { return std::get<int>(get(cfg_hkHintQuietSecs)); };
    bool getHKVerboseLogs() { return std::get<bool>(get(cfg_hkVerboseLogs)); };
    uint32_t getHKHintStaleSecs() { return std::get<int>(get(cfg_hkHintStaleSecs)); };
    uint32_t getHKHintLikelyNRSecs() { return std::get<int>(get(cfg_hkHintLikelyNRSecs)); };
#ifdef RATGDO32_DISCO
    uint32_t getVehicleThreshold() { return std::get<int>(get(cfg_vehicleThreshold)); };
    bool getLaserEnabled() { return std::get<bool>(get(cfg_laserEnabled)); };
    bool getLaserHomeKit() { return std::get<bool>(get(cfg_laserHomeKit)); };
    bool getVehicleHomeKit() { return std::get<bool>(get(cfg_vehicleHomeKit)); };
    bool getVehicleOccupancyHomeKit() { return std::get<bool>(get(cfg_vehicleOccupancyHomeKit)); };
    bool getVehicleArrivingHomeKit() { return std::get<bool>(get(cfg_vehicleArrivingHomeKit)); };
    bool getVehicleDepartingHomeKit() { return std::get<bool>(get(cfg_vehicleDepartingHomeKit)); };
    uint32_t getAssistDuration() { return std::get<int>(get(cfg_assistDuration)); };
    bool getTTCsound() { return std::get<bool>(get(cfg_TTCsound)); };
#endif
#ifndef ESP8266
    bool getUseSWserial() { return std::get<bool>(get(cfg_useSWserial)); };
    uint32_t getOccupancyDuration() { return std::get<int>(get(cfg_occupancyDuration)); };
    bool getEnableIPv6() { return std::get<bool>(get(cfg_enableIPv6)); };
    bool getEnableHomeSpanCLI() { return std::get<bool>(get(cfg_homespanCLI)); };
    bool getLightHomeKit() { return std::get<bool>(get(cfg_lightHomeKit)); };
    bool getMotionHomeKit() { return std::get<bool>(get(cfg_motionHomeKit)); };
    // HK-FC (fork addition, ESP32-only).
    // HK-FC tri-state mode: 0=off, 1=companion tile, 2=replace primary close.
    int      getForceCloseHomeKit()        { return std::get<int>(get(cfg_forceCloseHomeKit)); };
    // 2-attempt mechanic: per-press hold (total = 2× this + 1500 gap).
    uint32_t getForceCloseHoldMs()         { return std::get<int>(get(cfg_forceCloseHoldMs)); };
    // HK-FC single-hold mechanic: false=2-attempt sequence (legacy), true=single continuous press.
    bool     getForceCloseSingleHold()     { return std::get<bool>(get(cfg_forceCloseSingleHold)); };
    // Single-hold mechanic: total continuous hold duration.
    uint32_t getForceCloseHoldMsSingle()   { return std::get<int>(get(cfg_forceCloseHoldMsSingle)); };
#endif
};
extern userSettings *userConfig;

#ifdef ESP8266
// No NVRAM on ESP8266 so just use simple read/write from files
uint32_t read_int_from_file(const char *filename, uint32_t defaultValue = 0);
void write_int_to_file(const char *filename, uint32_t value);
bool read_blob_from_file(const char *filename, void *value, size_t size);
void write_blob_to_file(const char *filename, const void *value, size_t size);
void delete_file(const char *filename);
#define read_door_int read_int_from_file
#define write_door_int write_int_to_file
#define read_door_data read_blob_from_file
#define write_door_data write_blob_to_file
#define erase_door_data delete_file
#else
class nvRamClass
{
private:
    nvs_handle_t nvHandle;
    static nvRamClass *instancePtr;
    nvRamClass();

public:
    nvRamClass(const nvRamClass &obj) = delete;
    static nvRamClass *getInstance() { return instancePtr; };

    int32_t read(const std::string &constKey, const int32_t dflt);
    int32_t read(const std::string &constKey) { return read(constKey, (int32_t)0); };
    std::string read(const std::string &constKey, const char *dflt);
    bool write(const std::string &constKey, const int32_t value, bool commit);
    bool write(const std::string &constKey, const int32_t value) { return write(constKey, value, true); };
    bool write(const std::string &constKey, const char *value, bool commit);
    bool write(const std::string &constKey, const char *value) { return write(constKey, value, true); };
    bool writeBlob(const std::string &constKey, const void *value, size_t size, bool commit);
    bool writeBlob(const std::string &constKey, const void *value, size_t size) { return writeBlob(constKey, value, size, true); };
    bool readBlob(const std::string &constKey, void *value, size_t size);
    bool erase(const std::string &constKey);
    void erase();
};
extern nvRamClass *nvRam;
#define read_door_int nvRam->read
#define write_door_int nvRam->write
#define read_door_str nvRam->read
#define write_door_str nvRam->write
#define read_door_data nvRam->readBlob
#define write_door_data nvRam->writeBlob
#define erase_door_data nvRam->erase
#endif
