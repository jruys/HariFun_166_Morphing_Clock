// =======================================================================================
// MorphingClock32 - Clean ESP32 Edition (v3.22)
// Hardware : Mini 32 v1.0.0 (ESP-WROOM-32) + Brian Lough Mini 32 PxMatrix Shield + 64x32 HUB75
// Libraries: ESP32 Arduino Core 2.x / 3.x (LittleFS, native SNTP/TZ, ESPmDNS, Update),
//            PxMatrix, WiFiManager (>= 2.0.17), PubSubClient (>= 2.8)
// =======================================================================================

#ifndef ESP32
#error "MorphingClock32 targets ESP32 boards (select WEMOS D1 MINI ESP32 or ESP32 Dev Module)."
#endif

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Update.h>
#include <WiFiManager.h>
#include <PubSubClient.h>
#include <LittleFS.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <lwip/ip_addr.h>
#if __has_include(<esp_sntp.h>)
  #include <esp_sntp.h>
#else
  #include <sntp.h>
#endif
#include <time.h>
#include <sys/time.h>

#include <freertos/semphr.h>
// ESP32 Arduino Core 3.2+ compatibility fix for upstream PxMatrix GPIO_REG_SET/CLEAR macros
#if __has_include("soc/gpio_struct.h")
  #include "soc/gpio_struct.h"
#endif
#if __has_include("hal/gpio_ll.h")
  #include "hal/gpio_ll.h"
#endif
#include <PxMatrix.h>

#include "Digit.h"

#define FW_VERSION_STR "v3.22"
const char* FW_VERSION = FW_VERSION_STR;
const char FW_MARKER[] = "@@MORPHCLK|ESP32|" FW_VERSION_STR "@@";

// --- Matrix Hardware Configuration (Brian Lough Mini 32 PxMatrix Shield + 64x32 HUB75) ---
// Uses ESP32 HSPI defaults (CLK=14, MOSI=13) via PxMatrix + JOUT1 ribbon cable.
// Note: Brian Lough's Mini 32 shield wires P_OE to GPIO 2 (not GPIO 16 from newer PxMatrix examples).
#define MATRIX_WIDTH       64
#define MATRIX_HEIGHT      32
#define MATRIX_SCAN_RATE   16 // 1/16 scan (most 64x32 panels); change to 8 for 1/8 scan
#define DISPLAY_DRAW_TIME        70 // Row on-time in microseconds (10-70); lower if ghosting/flicker occurs
#define DISPLAY_REFRESH_DELAY_MS  1 // Unconditional yield between refresh passes so loop()/HTTP never starve

#define P_LAT 22
#define P_A   19
#define P_B   23
#define P_C   18
#define P_D   5
#define P_E   15
#define P_OE  2

PxMATRIX display(MATRIX_WIDTH, MATRIX_HEIGHT, P_LAT, P_OE, P_A, P_B, P_C, P_D, P_E);

void configureMatrixQuirks() {
  // Uncomment any hooks needed by your specific HUB75 panel:
  // display.setColorOrder(RRGGBB);       // Try RBG, GBR, GRB, BGR, BRG if colors are swapped
  // display.setMuxPattern(STRAIGHT);     // Or BINARY / SHIFTREG_ABC
  // display.setMuxDelay(0, 1, 0, 0, 0);  // Reduce ghosting on some panels
  // display.setDriverChip(FM6124);       // Or FM6126A for FM612x driver ICs
  display.setFastUpdate(true);            // Faster SPI clocking on compatible panels
  // display.setRotation(2);              // Flip display 180 deg (upside-down mounting)
  // display.setRotate(true);             // Rotate display 90 deg if mounted sideways
}

// FreeRTOS display refresh task (runs in normal task context at priority 2 — above loopTask —
// with an unconditional vTaskDelay() so Core 1 never spins in a catch-up loop and WebServer/MQTT
// stay responsive while display refresh remains flicker-free). A recursive mutex synchronizes
// framebuffer mutations and suspendDisplay() against display.display() so redraws never tear
// and flash/OTA writes never race.
SemaphoreHandle_t displayMutex = nullptr;
TaskHandle_t displayTaskHandle = nullptr;
volatile bool displayRefreshEnabled = false;

struct DisplayLock {
  bool locked = false;
  DisplayLock() {
    if (displayMutex) {
      locked = (xSemaphoreTakeRecursive(displayMutex, portMAX_DELAY) == pdTRUE);
    }
  }
  ~DisplayLock() {
    if (locked) {
      xSemaphoreGiveRecursive(displayMutex);
    }
  }
};

void displayRefreshTask(void* /*pvParameters*/) {
  for (;;) {
    if (displayRefreshEnabled) {
      bool didRefresh = false;
      if (displayMutex && xSemaphoreTakeRecursive(displayMutex, portMAX_DELAY) == pdTRUE) {
        if (displayRefreshEnabled) {
          display.display(DISPLAY_DRAW_TIME);
          didRefresh = true;
        }
        xSemaphoreGiveRecursive(displayMutex);
      }
      vTaskDelay(pdMS_TO_TICKS(didRefresh ? DISPLAY_REFRESH_DELAY_MS : 5));
    } else {
      vTaskDelay(pdMS_TO_TICKS(5));
    }
  }
}

void suspendDisplay() {
  DisplayLock lock;
  displayRefreshEnabled = false;
  pinMode(P_OE, OUTPUT);
  digitalWrite(P_OE, HIGH); // Disable panel output cleanly (blank)
}

void resumeDisplay() {
  if (!displayMutex) {
    displayMutex = xSemaphoreCreateRecursiveMutex();
  }
  {
    DisplayLock lock;
    displayRefreshEnabled = true;
  }
  if (!displayTaskHandle) {
    xTaskCreatePinnedToCore(displayRefreshTask, "px_disp", 2048, nullptr, 2, &displayTaskHandle, 1);
  }
}

// --- Digits & Base Coordinates ---
#define NUM_DIGITS 6
Digit* digits[NUM_DIGITS];

// Small 6-digit layout (HH:MM:SS) — 8x15 digits (segW=6, segH=6)
static const int16_t SMALL_BASE_X[NUM_DIGITS] = {
  63 - 1 - 9 * 1, // 53: Seconds Units
  63 - 1 - 9 * 2, // 44: Seconds Tens
  63 - 4 - 9 * 3, // 32: Minutes Units
  63 - 4 - 9 * 4, // 23: Minutes Tens
  63 - 7 - 9 * 5, // 11: Hours Units
  63 - 7 - 9 * 6  //  2: Hours Tens
};
static const int16_t SMALL_BASE_Y = 8;

// Large 4-digit layout (HH:MM) — 12x23 digits (segW=10, segH=10), centered on 64x32
static const int16_t LARGE_BASE_X[NUM_DIGITS] = {
  0,  // Seconds Units (unused)
  0,  // Seconds Tens (unused)
  49, // Minutes Units (49..60)
  35, // Minutes Tens  (35..46) — colon at 31..32
  17, // Hours Units   (17..28)
  3   // Hours Tens    ( 3..14)
};
static const int16_t LARGE_BASE_Y = 4;

// --- Configuration ---
enum NightAction : uint8_t {
  NIGHT_OFF = 0,
  NIGHT_COLOR = 1
};

enum TestMode : uint8_t {
  TEST_NONE = 0,
  TEST_RED = 1,
  TEST_GREEN = 2,
  TEST_BLUE = 3,
  TEST_EIGHTS = 4
};

// Default dual-panel calibrated 4-bit BCM rainbow palette: H1, H2, M1, M2, S1, S2, Colons
static const uint8_t DEFAULT_RAINBOW_RGB[7][3] = {
  { 15,  0,  0 }, // 0: H1 (Hours Tens)    - Red     (#FF0000)
  {  8,  7,  0 }, // 1: H2 (Hours Units)   - Yellow  (#887700)
  {  0,  9,  0 }, // 2: M1 (Minutes Tens)  - Green   (#009900)
  {  0,  7,  7 }, // 3: M2 (Minutes Units) - Cyan    (#007777)
  {  0,  4, 15 }, // 4: S1 (Seconds Tens)  - Blue    (#0044FF)
  { 11,  0, 11 }, // 5: S2 (Seconds Units) - Magenta (#BB00BB)
  {  6,  6,  6 }  // 6: Colons             - White   (#666666)
};

static const char WEB_AUTH_USER[] = "admin";
static const unsigned long BOOT_AUTH_GRACE_MS = 10UL * 60UL * 1000UL; // 10 min post-boot unlock

struct Config {
  char deviceName[25] = "Morphing Clock";    // Web UI display name (max 24 chars)
  char tz[48] = "CET-1CEST,M3.5.0,M10.5.0/3"; // Europe/Amsterdam default
  char ntpServer[64] = "pool.ntp.org";
  bool hour24 = true;
  bool leadingZero = true;
  bool showSeconds = true;
  bool blinkColon = false;
  char colorHex[8] = "#FF0000";
  bool rainbowMode = false;
  uint8_t morphStyle = MORPH_SLIDE;
  uint16_t morphDelay = 30;
  bool boldFont = false;
  bool nightEnabled = false;
  uint8_t nightStart = 22;
  uint8_t nightEnd = 7;
  uint8_t nightAction = NIGHT_OFF; // 0 = pitch black, 1 = color override
  char nightColorHex[8] = "#200000";
  int8_t offsetX = 0;
  int8_t offsetY = 0;
  bool mqttEnabled = false;
  char mqttBroker[64] = "";
  uint16_t mqttPort = 1883;
  char mqttUser[32] = "";
  char mqttPass[32] = "";
  char mqttPrefix[32] = "morphclock";
  uint8_t rainbowRgb[7][3] = {
    { 15,  0,  0 },
    {  8,  7,  0 },
    {  0,  9,  0 },
    {  0,  7,  7 },
    {  0,  4, 15 },
    { 11,  0, 11 },
    {  6,  6,  6 }
  };
  char webPass[33] = ""; // Empty = Web UI Basic Auth disabled

  bool rainbowEquals(const Config& b) const {
    return memcmp(rainbowRgb, b.rainbowRgb, sizeof(rainbowRgb)) == 0;
  }

  bool equals(const Config& b) const {
    return strcmp(deviceName, b.deviceName) == 0 &&
           strcmp(tz, b.tz) == 0 &&
           strcmp(ntpServer, b.ntpServer) == 0 &&
           hour24 == b.hour24 &&
           leadingZero == b.leadingZero &&
           showSeconds == b.showSeconds &&
           blinkColon == b.blinkColon &&
           strcmp(colorHex, b.colorHex) == 0 &&
           rainbowMode == b.rainbowMode &&
           morphStyle == b.morphStyle &&
           morphDelay == b.morphDelay &&
           boldFont == b.boldFont &&
           nightEnabled == b.nightEnabled &&
           nightStart == b.nightStart &&
           nightEnd == b.nightEnd &&
           nightAction == b.nightAction &&
           strcmp(nightColorHex, b.nightColorHex) == 0 &&
           offsetX == b.offsetX &&
           offsetY == b.offsetY &&
           mqttEnabled == b.mqttEnabled &&
           strcmp(mqttBroker, b.mqttBroker) == 0 &&
           mqttPort == b.mqttPort &&
           strcmp(mqttUser, b.mqttUser) == 0 &&
           strcmp(mqttPass, b.mqttPass) == 0 &&
           strcmp(mqttPrefix, b.mqttPrefix) == 0 &&
           rainbowEquals(b) &&
           strcmp(webPass, b.webPass) == 0;
  }

  bool mqttEquals(const Config& b) const {
    return mqttEnabled == b.mqttEnabled &&
           strcmp(mqttBroker, b.mqttBroker) == 0 &&
           mqttPort == b.mqttPort &&
           strcmp(mqttUser, b.mqttUser) == 0 &&
           strcmp(mqttPass, b.mqttPass) == 0 &&
           strcmp(mqttPrefix, b.mqttPrefix) == 0;
  }
};

Config cfg;
Config savedCfg;
const char* CONFIG_PATH = "/config.txt";
const char* CONFIG_TMP_PATH = "/config.tmp";
char mdnsHost[32] = "morphclock";
char dhcpNtpServer[48] = "";
char activeNtpPrimary[64] = "";
char activeNtpFallback[64] = "";

WebServer server(80);

inline void disableNagle() {
  auto c = server.client();
  if (c) c.setNoDelay(true);
}

// Single-shot buffered HTTP response (avoids ESP32 WebServer micro-chunking & TCP Delayed ACK stalls)
struct HttpResponseBuf {
  String body;
  explicit HttpResponseBuf(size_t reserveBytes) { body.reserve(reserveBytes); }
  inline void add(const char* s) { if (s && *s) body += s; }
  void send(int code, const char* contentType) {
    disableNagle();
    server.send(code, contentType, body);
  }
};
WiFiClient mqttWifiClient;
PubSubClient mqttClient(mqttWifiClient);

// --- Runtime State ---
volatile bool ntpSynced = false;
volatile bool settingManualTime = false;
bool clockInitialized = false;
bool displaySleeping = false;
bool manualSleep = false;
uint8_t testMode = TEST_NONE;
unsigned long testStartMs = 0;
static const unsigned long TEST_TIMEOUT_MS = 5UL * 60UL * 1000UL;
bool lastColonVisible = true;
uint16_t lastActiveColor = 0;
uint16_t lastColonColor = 0;
bool lastRainbowActive = false;
time_t lastRenderedEpoch = 0;
unsigned long secondTickMs = 0;
int prevH = -1, prevM = -1, prevS = -1;
bool pendingReboot = false;
bool pendingResetWifi = false;
unsigned long pendingRebootAtMs = 0;

void scheduleReboot(bool resetWifi = false, unsigned long delayMs = 400) {
  pendingReboot = true;
  pendingResetWifi = resetWifi;
  pendingRebootAtMs = millis() + delayMs;
}

// --- Rainbow Calibration Preview & Web Auth Runtime State ---
bool rainbowPreviewOverride = false;
unsigned long rainbowPreviewStartMs = 0;

unsigned long bootAuthStartMs = 0;
bool bootGraceExpired = false;
bool otaUploadAuthorized = false;

void updateBootAuthGrace() {
  if (!bootGraceExpired && (millis() - bootAuthStartMs) >= BOOT_AUTH_GRACE_MS) {
    bootGraceExpired = true;
  }
}

bool isWebAuthEnabled() {
  return cfg.webPass[0] != '\0';
}

bool isBootGraceActive() {
  updateBootAuthGrace();
  return !bootGraceExpired;
}

uint8_t bootGraceMinutesLeft() {
  if (!isBootGraceActive()) return 0;
  unsigned long elapsed = millis() - bootAuthStartMs;
  if (elapsed >= BOOT_AUTH_GRACE_MS) return 0;
  unsigned long remMs = BOOT_AUTH_GRACE_MS - elapsed;
  uint8_t mins = (uint8_t)((remMs + 59999UL) / 60000UL);
  return mins < 1 ? 1 : mins;
}

bool isWebAuthEnforced() {
  return isWebAuthEnabled() && !isBootGraceActive();
}

bool requireAuth() {
  disableNagle();
  if (!isWebAuthEnforced()) return true;
  if (server.authenticate(WEB_AUTH_USER, cfg.webPass)) return true;
  server.requestAuthentication(BASIC_AUTH, "Morphing Clock", "Authentication required");
  return false;
}

// --- MQTT Runtime State ---
unsigned long mqttNextAttemptMs = 0;
unsigned long mqttBackoffMs = 5000;
bool mqttStateDirty = false;
char mqttClientId[28] = "";

// --- Notification Banner State (AWTRIX-style /notify) ---
static const size_t NOTIFY_MAX_LEN = 160;
bool notifyActive = false;
char notifyText[NOTIFY_MAX_LEN + 1] = "";
int16_t notifyTextLen = 0;
int16_t notifyTextW = 0;
uint16_t notifyColor = 0;
uint16_t notifyBg = 0;
bool notifyScrolling = false;
int16_t notifyX = 0;
int16_t notifyY = 9;
uint8_t notifySize = 2;
uint16_t notifyStepMs = 40;
unsigned long notifyStartMs = 0;
unsigned long notifyLastStepMs = 0;
unsigned long notifyDurationMs = 5000;
uint8_t notifyRepeatTarget = 0; // 0 = use duration (min 1 pass when scrolling)
uint8_t notifyPassCount = 0;
bool notifyHold = false;
bool notifyWakeup = false;

portMUX_TYPE ntpStatsMux = portMUX_INITIALIZER_UNLOCKED;
time_t lastNtpSyncEpoch = 0;
uint32_t lastNtpSyncUptimeSec = 0;
uint32_t ntpSyncCount = 0;

uint32_t getUptimeSec() {
  int64_t us = esp_timer_get_time();
  return (us > 0) ? (uint32_t)((uint64_t)us / 1000000ULL) : 0;
}

void onNtpSync(struct timeval* /*tv*/) {
  if (!settingManualTime) {
    uint32_t syncUp = getUptimeSec();
    time_t now = time(nullptr);
    portENTER_CRITICAL(&ntpStatsMux);
    ntpSynced = true;
    ntpSyncCount++;
    lastNtpSyncUptimeSec = syncUp;
    if (now > 1700000000) {
      lastNtpSyncEpoch = now;
    }
    portEXIT_CRITICAL(&ntpStatsMux);
  }
}

void setSystemEpoch(time_t epoch) {
  settingManualTime = true;
  struct timeval tv = { epoch, 0 };
  settimeofday(&tv, nullptr);
  settingManualTime = false;
}

void setDefaultNoonTime() {
  setenv("TZ", cfg.tz, 1);
  tzset();
  struct tm tmDef = {};
  tmDef.tm_year = 2026 - 1900;
  tmDef.tm_mon  = 0;
  tmDef.tm_mday = 1;
  tmDef.tm_hour = 12;
  tmDef.tm_min  = 0;
  tmDef.tm_sec  = 0;
  tmDef.tm_isdst = -1;
  time_t tDef = mktime(&tmDef);
  if (tDef < 1700000000) tDef = 1767268800; // Fallback 2026-01-01 12:00:00 UTC
  setSystemEpoch(tDef);
}

// --- Dynamic Shift Bounds ---
int8_t minOffsetX() { return cfg.showSeconds ? -2 : -3; }
int8_t maxOffsetX() { return 3; }
int8_t minOffsetY() { return cfg.showSeconds ? -9 : -5; }
int8_t maxOffsetY() { return cfg.showSeconds ?  8 :  4; }

void clampOffsets() {
  cfg.offsetX = constrain(cfg.offsetX, minOffsetX(), maxOffsetX());
  cfg.offsetY = constrain(cfg.offsetY, minOffsetY(), maxOffsetY());
}

// --- Helpers ---
bool isValidHexColor(const String& s) {
  if (s.length() != 7 || s[0] != '#') return false;
  for (int i = 1; i < 7; i++) {
    if (!isxdigit(s[i])) return false;
  }
  return true;
}

uint16_t hexToColor565(const char* hex) {
  const char* p = (hex[0] == '#') ? hex + 1 : hex;
  unsigned long rgb = strtoul(p, nullptr, 16);
  uint8_t r = (rgb >> 16) & 0xFF;
  uint8_t g = (rgb >> 8) & 0xFF;
  uint8_t b = rgb & 0xFF;
  return display.color565(r, g, b);
}

bool parseFlexHexColor(const String& raw, uint16_t& outColor) {
  String s = raw;
  s.trim();
  if (s.length() == 7 && s[0] == '#') {
    s = s.substring(1);
  }
  if (s.length() != 6) return false;
  for (int i = 0; i < 6; i++) {
    if (!isxdigit((unsigned char)s[i])) return false;
  }
  outColor = hexToColor565(s.c_str());
  return true;
}

void sanitizePrefix(char* dst, size_t dstSize, const char* src) {
  while (*src == '/' || *src == ' ' || *src == '\t') src++;
  size_t len = 0;
  while (*src && len + 1 < dstSize) {
    char c = *src++;
    if (c >= 33 && c <= 126 && c != '#' && c != '+') {
      dst[len++] = c;
    }
  }
  while (len > 0 && dst[len - 1] == '/') len--;
  dst[len] = '\0';
  if (len == 0) {
    strncpy(dst, "morphclock", dstSize - 1);
    dst[dstSize - 1] = '\0';
  }
}

void sanitizeDeviceName(char* dst, size_t dstSize, const char* src) {
  while (*src == ' ' || *src == '\t') src++;
  size_t len = 0;
  while (*src && len + 1 < dstSize) {
    unsigned char c = (unsigned char)*src++;
    if (c >= 32 && c != 127) {
      dst[len++] = (char)c;
    }
  }
  while (len > 0 && (dst[len - 1] == ' ' || dst[len - 1] == '\t')) len--;
  dst[len] = '\0';
  if (len == 0) {
    strncpy(dst, "Morphing Clock", dstSize - 1);
    dst[dstSize - 1] = '\0';
  }
}

void buildSlugHostname(const char* name, char* dst, size_t dstSize) {
  if (!name || name[0] == '\0' ||
      strcasecmp(name, "Morphing Clock") == 0 ||
      strcasecmp(name, "MorphClock") == 0) {
    strncpy(dst, "morphclock", dstSize - 1);
    dst[dstSize - 1] = '\0';
    return;
  }
  size_t len = 0;
  bool lastDash = false;
  while (*name && len + 1 < dstSize) {
    unsigned char c = (unsigned char)*name++;
    if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
      dst[len++] = (char)c;
      lastDash = false;
    } else if ((c == ' ' || c == '-' || c == '_') && len > 0 && !lastDash) {
      dst[len++] = '-';
      lastDash = true;
    }
  }
  while (len > 0 && dst[len - 1] == '-') len--;
  dst[len] = '\0';
  if (len == 0) {
    strncpy(dst, "morphclock", dstSize - 1);
    dst[dstSize - 1] = '\0';
  }
}

void syncHostnameAndMdns() {
  char nextHost[32];
  buildSlugHostname(cfg.deviceName, nextHost, sizeof(nextHost));
  if (strcmp(mdnsHost, nextHost) != 0) {
    strncpy(mdnsHost, nextHost, sizeof(mdnsHost) - 1);
    mdnsHost[sizeof(mdnsHost) - 1] = '\0';
    WiFi.setHostname(mdnsHost);
    MDNS.end();
    if (MDNS.begin(mdnsHost)) {
      MDNS.addService("http", "tcp", 80);
    }
  }
}

void htmlEscape(const char* src, char* dst, size_t dstSize) {
  size_t pos = 0;
  while (*src && pos + 1 < dstSize) {
    const char* rep = nullptr;
    switch (*src) {
      case '&':  rep = "&amp;";  break;
      case '<':  rep = "&lt;";   break;
      case '>':  rep = "&gt;";   break;
      case '"':  rep = "&quot;"; break;
      case '\'': rep = "&#39;";  break;
    }
    if (rep) {
      size_t rlen = strlen(rep);
      if (pos + rlen >= dstSize) break;
      memcpy(dst + pos, rep, rlen);
      pos += rlen;
    } else {
      dst[pos++] = *src;
    }
    src++;
  }
  dst[pos] = '\0';
}

void jsonEscape(const char* src, char* dst, size_t dstSize) {
  size_t pos = 0;
  while (*src && pos + 1 < dstSize) {
    char c = *src++;
    if (c == '"' || c == '\\') {
      if (pos + 2 >= dstSize) break;
      dst[pos++] = '\\';
      dst[pos++] = c;
    } else if ((unsigned char)c >= 32) {
      dst[pos++] = c;
    }
  }
  dst[pos] = '\0';
}

bool isNightHour(int hour24) {
  if (!cfg.nightEnabled || cfg.nightStart == cfg.nightEnd) return false;
  if (cfg.nightStart > cfg.nightEnd) {
    return (hour24 >= cfg.nightStart || hour24 < cfg.nightEnd);
  }
  return (hour24 >= cfg.nightStart && hour24 < cfg.nightEnd);
}

int getCurrentHour24() {
  time_t now = time(nullptr);
  if (now < 1700000000) return 12;
  struct tm t;
  localtime_r(&now, &t);
  return t.tm_hour;
}

bool isNightColorActive() {
  return isNightHour(getCurrentHour24()) && cfg.nightAction == NIGHT_COLOR;
}

bool isRainbowActive() {
  return rainbowPreviewOverride || (cfg.rainbowMode && !isNightColorActive());
}

uint16_t getActiveColor() {
  if (isNightColorActive()) {
    return hexToColor565(cfg.nightColorHex);
  }
  return hexToColor565(cfg.colorHex);
}

uint16_t rainbowSlotColor(uint8_t slot) {
  if (slot >= 7) slot = 6;
  uint8_t r = (uint8_t)(cfg.rainbowRgb[slot][0] * 17);
  uint8_t g = (uint8_t)(cfg.rainbowRgb[slot][1] * 17);
  uint8_t b = (uint8_t)(cfg.rainbowRgb[slot][2] * 17);
  return display.color565(r, g, b);
}

uint16_t getDigitColor(int idx) {
  if (!isRainbowActive()) {
    return getActiveColor();
  }
  if (cfg.showSeconds) {
    // 6-digit HH:MM:SS rainbow: digit idx 5..0 -> palette slots 0..5 (H1..S2)
    if (idx >= 0 && idx <= 5) return rainbowSlotColor((uint8_t)(5 - idx));
    return rainbowSlotColor(6);
  } else {
    // 4-digit Large HH:MM rainbow: pulls from H1(0), H2(1), M2(3), S2(5)
    switch (idx) {
      case 5: return rainbowSlotColor(0); // Hours Tens    : H1
      case 4: return rainbowSlotColor(1); // Hours Units   : H2
      case 3: return rainbowSlotColor(3); // Minutes Tens  : M2
      case 2: return rainbowSlotColor(5); // Minutes Units : S2
      default: return 0;
    }
  }
}

uint16_t getColonColor() {
  if (isRainbowActive()) {
    return rainbowSlotColor(6); // Palette slot 6: Colons
  }
  return getActiveColor();
}

void applyDigitLayout() {
  clampOffsets();
  uint8_t seg = cfg.showSeconds ? 6 : 10;
  int16_t baseY = cfg.showSeconds ? SMALL_BASE_Y : LARGE_BASE_Y;
  const int16_t* baseX = cfg.showSeconds ? SMALL_BASE_X : LARGE_BASE_X;
  int16_t yPos = baseY - cfg.offsetY; // Positive offsetY moves clock down

  for (int i = 0; i < NUM_DIGITS; i++) {
    digits[i]->SetGeometry(seg, seg, baseX[i] + cfg.offsetX, yPos);
    digits[i]->SetMorphStyle(cfg.morphStyle);
  }
}

void printMatrixLine(const char* text, int16_t y, bool rightAlign = false) {
  if (!text || !text[0]) return;
  int16_t x = 2;
  if (rightAlign) {
    int16_t w = (int16_t)strlen(text) * 6 - 1; // 5x7 font: 6px pitch, 1px trailing gap
    x = 62 - w;                                // 2px right margin matching 2px left margin
    if (x < 2) x = 2;
  }
  display.setCursor(x, y);
  display.print(text);
}

void showStatus(const char* line1, const char* line2 = "", const char* line3 = "",
                bool rAlign2 = false, bool rAlign3 = false) {
  DisplayLock lock;
  display.clearDisplay();
  display.setTextWrap(false);
  display.setTextSize(1);
  display.setTextColor(display.color565(0, 220, 0));
  printMatrixLine(line1, 2, false);
  printMatrixLine(line2, 12, rAlign2);
  printMatrixLine(line3, 22, rAlign3);
}

void showIpOnMatrix() {
  String ip = WiFi.localIP().toString();
  if (ip.length() <= 10) {
    showStatus("IP:", ip.c_str(), "Sync NTP..");
  } else {
    int secondDot = ip.indexOf('.', ip.indexOf('.') + 1);
    if (secondDot > 0) {
      String part1 = ip.substring(0, secondDot);
      String part2 = ip.substring(secondDot);
      showStatus(part1.c_str(), part2.c_str(), "Sync NTP..", true, false);
    } else {
      showStatus(ip.c_str(), "", "Sync NTP..");
    }
  }
}

void setSntpDhcpMode(bool enable) {
#if defined(ESP_ARDUINO_VERSION) && (ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0))
  esp_sntp_servermode_dhcp(enable ? 1 : 0);
#else
  sntp_servermode_dhcp(enable ? 1 : 0);
#endif
}

void captureDhcpNtp() {
  dhcpNtpServer[0] = '\0';
#if defined(ESP_ARDUINO_VERSION) && (ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0))
  const ip_addr_t* raw = esp_sntp_getserver(0);
#else
  const ip_addr_t* raw = sntp_getserver(0);
#endif
  if (raw && !ip_addr_isany(raw)) {
    const char* s = ipaddr_ntoa(raw);
    if (s && s[0] != '\0' && strcmp(s, "0.0.0.0") != 0) {
      strncpy(dhcpNtpServer, s, sizeof(dhcpNtpServer) - 1);
      dhcpNtpServer[sizeof(dhcpNtpServer) - 1] = '\0';
    }
  }
}

void configureNtp() {
  bool useAuto = (cfg.ntpServer[0] == '\0' || strcmp(cfg.ntpServer, "pool.ntp.org") == 0);
  // Prevent DHCP lease renewals from overwriting a custom NTP server
  setSntpDhcpMode(useAuto);
  const char* primary = nullptr;
  const char* fallback = "pool.ntp.org";
  if (useAuto && dhcpNtpServer[0] != '\0') {
    primary = dhcpNtpServer;
    fallback = "pool.ntp.org";
  } else if (cfg.ntpServer[0] != '\0') {
    primary = cfg.ntpServer;
    fallback = (strcmp(primary, "pool.ntp.org") == 0) ? "time.nist.gov" : "pool.ntp.org";
  } else {
    primary = "pool.ntp.org";
    fallback = "time.nist.gov";
  }
  strncpy(activeNtpPrimary, primary ? primary : "", sizeof(activeNtpPrimary) - 1);
  activeNtpPrimary[sizeof(activeNtpPrimary) - 1] = '\0';
  strncpy(activeNtpFallback, fallback ? fallback : "", sizeof(activeNtpFallback) - 1);
  activeNtpFallback[sizeof(activeNtpFallback) - 1] = '\0';
  configTzTime(cfg.tz, primary, fallback);
}

// --- Persistence (LittleFS key=value with OE blanking during flash write) ---
void loadConfig() {
  if (!LittleFS.exists(CONFIG_PATH)) {
    savedCfg = cfg;
    return;
  }
  File f = LittleFS.open(CONFIG_PATH, "r");
  if (!f) {
    savedCfg = cfg;
    return;
  }

  bool sawMqttEn = false;
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    int eq = line.indexOf('=');
    if (eq <= 0) continue;
    String k = line.substring(0, eq);
    String v = line.substring(eq + 1);

    if (k == "tz" && v.length() > 0) {
      strncpy(cfg.tz, v.c_str(), sizeof(cfg.tz) - 1);
      cfg.tz[sizeof(cfg.tz) - 1] = '\0';
    } else if (k == "ntp") {
      strncpy(cfg.ntpServer, v.c_str(), sizeof(cfg.ntpServer) - 1);
      cfg.ntpServer[sizeof(cfg.ntpServer) - 1] = '\0';
    } else if (k == "h24") {
      cfg.hour24 = (v == "1");
    } else if (k == "lead0") {
      cfg.leadingZero = (v == "1");
    } else if (k == "sec") {
      cfg.showSeconds = (v == "1");
    } else if (k == "blink") {
      cfg.blinkColon = (v == "1");
    } else if (k == "color" && isValidHexColor(v)) {
      v.toUpperCase();
      strncpy(cfg.colorHex, v.c_str(), sizeof(cfg.colorHex) - 1);
      cfg.colorHex[sizeof(cfg.colorHex) - 1] = '\0';
    } else if (k == "rainbow") {
      cfg.rainbowMode = (v == "1");
    } else if (k == "mstyle") {
      cfg.morphStyle = constrain(v.toInt(), 0, (int)MORPH_NONE);
    } else if (k == "morph") {
      cfg.morphDelay = constrain(v.toInt(), 5, 250);
    } else if (k == "bold") {
      cfg.boldFont = (v == "1");
    } else if (k == "nm_en") {
      cfg.nightEnabled = (v == "1");
    } else if (k == "nm_start") {
      cfg.nightStart = constrain(v.toInt(), 0, 23);
    } else if (k == "nm_end") {
      cfg.nightEnd = constrain(v.toInt(), 0, 23);
    } else if (k == "nm_act") {
      cfg.nightAction = (v == "1") ? NIGHT_COLOR : NIGHT_OFF;
    } else if (k == "nm_col" && isValidHexColor(v)) {
      v.toUpperCase();
      strncpy(cfg.nightColorHex, v.c_str(), sizeof(cfg.nightColorHex) - 1);
      cfg.nightColorHex[sizeof(cfg.nightColorHex) - 1] = '\0';
    } else if (k == "off_x") {
      cfg.offsetX = v.toInt();
    } else if (k == "off_y") {
      cfg.offsetY = v.toInt();
    } else if (k == "name") {
      sanitizeDeviceName(cfg.deviceName, sizeof(cfg.deviceName), v.c_str());
    } else if (k == "mqtt_en") {
      cfg.mqttEnabled = (v == "1");
      sawMqttEn = true;
    } else if (k == "mqtt_host") {
      strncpy(cfg.mqttBroker, v.c_str(), sizeof(cfg.mqttBroker) - 1);
      cfg.mqttBroker[sizeof(cfg.mqttBroker) - 1] = '\0';
    } else if (k == "mqtt_port") {
      int p = v.toInt();
      cfg.mqttPort = (p >= 1 && p <= 65535) ? (uint16_t)p : 1883;
    } else if (k == "mqtt_user") {
      strncpy(cfg.mqttUser, v.c_str(), sizeof(cfg.mqttUser) - 1);
      cfg.mqttUser[sizeof(cfg.mqttUser) - 1] = '\0';
    } else if (k == "mqtt_pass") {
      strncpy(cfg.mqttPass, v.c_str(), sizeof(cfg.mqttPass) - 1);
      cfg.mqttPass[sizeof(cfg.mqttPass) - 1] = '\0';
    } else if (k == "mqtt_topic") {
      sanitizePrefix(cfg.mqttPrefix, sizeof(cfg.mqttPrefix), v.c_str());
    } else if (k == "web_pass") {
      size_t j = 0;
      for (size_t i = 0; i < v.length() && j + 1 < sizeof(cfg.webPass); i++) {
        unsigned char c = (unsigned char)v[i];
        if (c >= 32 && c <= 126) cfg.webPass[j++] = (char)c;
      }
      cfg.webPass[j] = '\0';
    } else if (k.length() == 3 && k[0] == 'r' && k[1] == 'b' && k[2] >= '0' && k[2] <= '6') {
      int slot = k[2] - '0';
      int r = 0, g = 0, b = 0;
      if (sscanf(v.c_str(), "%d,%d,%d", &r, &g, &b) == 3) {
        cfg.rainbowRgb[slot][0] = (uint8_t)constrain(r, 0, 15);
        cfg.rainbowRgb[slot][1] = (uint8_t)constrain(g, 0, 15);
        cfg.rainbowRgb[slot][2] = (uint8_t)constrain(b, 0, 15);
      }
    }
  }
  f.close();
  // Legacy upgrade from v3.8.x: enable MQTT automatically if a broker was previously saved
  if (!sawMqttEn && cfg.mqttBroker[0] != '\0') {
    cfg.mqttEnabled = true;
  }
  clampOffsets();
  savedCfg = cfg;
}

bool writeConfigFile(bool useSaved) {
  const Config& c = useSaved ? savedCfg : cfg;
  suspendDisplay();

  bool ok = false;
  File f = LittleFS.open(CONFIG_TMP_PATH, "w");
  if (f) {
    bool writeOk = true;
    writeOk &= (f.printf("tz=%s\n", c.tz) > 0);
    writeOk &= (f.printf("ntp=%s\n", c.ntpServer) > 0);
    writeOk &= (f.printf("h24=%d\n", c.hour24 ? 1 : 0) > 0);
    writeOk &= (f.printf("lead0=%d\n", c.leadingZero ? 1 : 0) > 0);
    writeOk &= (f.printf("sec=%d\n", c.showSeconds ? 1 : 0) > 0);
    writeOk &= (f.printf("blink=%d\n", c.blinkColon ? 1 : 0) > 0);
    writeOk &= (f.printf("color=%s\n", c.colorHex) > 0);
    writeOk &= (f.printf("rainbow=%d\n", c.rainbowMode ? 1 : 0) > 0);
    writeOk &= (f.printf("mstyle=%u\n", c.morphStyle) > 0);
    writeOk &= (f.printf("morph=%u\n", c.morphDelay) > 0);
    writeOk &= (f.printf("bold=%d\n", c.boldFont ? 1 : 0) > 0);
    writeOk &= (f.printf("nm_en=%d\n", c.nightEnabled ? 1 : 0) > 0);
    writeOk &= (f.printf("nm_start=%u\n", c.nightStart) > 0);
    writeOk &= (f.printf("nm_end=%u\n", c.nightEnd) > 0);
    writeOk &= (f.printf("nm_act=%u\n", c.nightAction) > 0);
    writeOk &= (f.printf("nm_col=%s\n", c.nightColorHex) > 0);
    writeOk &= (f.printf("off_x=%d\n", c.offsetX) > 0);
    writeOk &= (f.printf("off_y=%d\n", c.offsetY) > 0);
    writeOk &= (f.printf("name=%s\n", c.deviceName) > 0);
    writeOk &= (f.printf("mqtt_en=%d\n", c.mqttEnabled ? 1 : 0) > 0);
    writeOk &= (f.printf("mqtt_host=%s\n", c.mqttBroker) > 0);
    writeOk &= (f.printf("mqtt_port=%u\n", c.mqttPort) > 0);
    writeOk &= (f.printf("mqtt_user=%s\n", c.mqttUser) > 0);
    writeOk &= (f.printf("mqtt_pass=%s\n", c.mqttPass) > 0);
    writeOk &= (f.printf("mqtt_topic=%s\n", c.mqttPrefix) > 0);
    writeOk &= (f.printf("web_pass=%s\n", c.webPass) > 0);
    for (int i = 0; i < 7; i++) {
      writeOk &= (f.printf("rb%d=%u,%u,%u\n", i, c.rainbowRgb[i][0], c.rainbowRgb[i][1], c.rainbowRgb[i][2]) > 0);
    }
    f.flush();
    f.close();
    if (writeOk) {
      ok = LittleFS.rename(CONFIG_TMP_PATH, CONFIG_PATH);
    }
    if (!ok) {
      LittleFS.remove(CONFIG_TMP_PATH);
    }
  }

  if (!displaySleeping || testMode != TEST_NONE || notifyActive) {
    resumeDisplay();
  }
  return ok;
}

bool saveConfigIfChanged() {
  if (cfg.equals(savedCfg)) {
    return false;
  }
  if (writeConfigFile(false)) {
    savedCfg = cfg;
    return true;
  }
  return false;
}

// --- Rendering, Night Mode & Pixel Test ---
bool isColonVisibleNow() {
  if (!cfg.blinkColon) return true;
  return (millis() - secondTickMs) < 500;
}

void drawColons(bool visible, uint16_t color) {
  DisplayLock lock;
  uint16_t colonCol = visible ? color : 0;
  digits[3]->DrawColon(colonCol);
  if (cfg.showSeconds) {
    digits[1]->DrawColon(colonCol);
  }
  lastColonVisible = visible;
}

void applyDisplayStyle() {
  DisplayLock lock;
  lastActiveColor = getActiveColor();
  lastColonColor = getColonColor();
  lastRainbowActive = isRainbowActive();

  for (int i = 0; i < NUM_DIGITS; i++) {
    digits[i]->SetColor(getDigitColor(i));
    digits[i]->SetBold(cfg.boldFont);
    digits[i]->SetMorphStyle(cfg.morphStyle);
  }

  if (clockInitialized && !displaySleeping && testMode == TEST_NONE && !notifyActive) {
    int firstDigit = cfg.showSeconds ? 0 : 2;
    for (int i = firstDigit; i < NUM_DIGITS; i++) {
      digits[i]->Redraw();
    }
    drawColons(isColonVisibleNow(), lastColonColor);
  }
}

void forceTimeRedraw() {
  DisplayLock lock;
  if (!clockInitialized || displaySleeping || testMode != TEST_NONE || notifyActive) return;
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);

  int displayHour = t.tm_hour;
  if (!cfg.hour24) {
    displayHour %= 12;
    if (displayHour == 0) displayHour = 12;
  }

  lastActiveColor = getActiveColor();
  lastColonColor = getColonColor();
  lastRainbowActive = isRainbowActive();

  applyDigitLayout();
  for (int i = 0; i < NUM_DIGITS; i++) {
    digits[i]->SetColor(getDigitColor(i));
    digits[i]->SetBold(cfg.boldFont);
  }

  display.clearDisplay();
  if (cfg.showSeconds) {
    digits[0]->Draw(t.tm_sec % 10);
    digits[1]->Draw(t.tm_sec / 10);
  } else {
    digits[0]->SetBlank(true);
    digits[1]->SetBlank(true);
  }
  digits[2]->Draw(t.tm_min % 10);
  digits[3]->Draw(t.tm_min / 10);
  digits[4]->Draw(displayHour % 10);
  if (!cfg.leadingZero && displayHour < 10) {
    digits[5]->SetBlank(true);
  } else {
    digits[5]->Draw(displayHour / 10);
  }
  drawColons(isColonVisibleNow(), lastColonColor);

  prevH = displayHour;
  prevM = t.tm_min;
  prevS = t.tm_sec;
}

bool shouldClockSleep(int hour24) {
  return manualSleep || (isNightHour(hour24) && (cfg.nightAction == NIGHT_OFF));
}

void updateNightState(int hour24) {
  if (testMode != TEST_NONE || notifyActive) return;

  bool shouldSleep = shouldClockSleep(hour24);

  if (shouldSleep && !displaySleeping) {
    displaySleeping = true;
    suspendDisplay();
    {
      DisplayLock lock;
      display.clearDisplay();
    }
    mqttStateDirty = true;
  } else if (!shouldSleep && displaySleeping) {
    displaySleeping = false;
    forceTimeRedraw();
    resumeDisplay();
    mqttStateDirty = true;
  } else if (!displaySleeping) {
    bool desiredRainbow = isRainbowActive();
    uint16_t desiredColor = getActiveColor();
    if (desiredRainbow != lastRainbowActive || desiredColor != lastActiveColor) {
      applyDisplayStyle();
    }
  }
}

void drawAllEights() {
  DisplayLock lock;
  lastActiveColor = getActiveColor();
  lastColonColor = getColonColor();
  lastRainbowActive = isRainbowActive();

  applyDigitLayout();
  for (int i = 0; i < NUM_DIGITS; i++) {
    digits[i]->SetColor(getDigitColor(i));
    digits[i]->SetBold(cfg.boldFont);
  }

  display.clearDisplay();
  if (cfg.showSeconds) {
    digits[0]->Draw(8);
    digits[1]->Draw(8);
  } else {
    digits[0]->SetBlank(true);
    digits[1]->SetBlank(true);
  }
  digits[2]->Draw(8);
  digits[3]->Draw(8);
  digits[4]->Draw(8);
  digits[5]->Draw(8);
  drawColons(true, lastColonColor);
}

void setTestMode(uint8_t mode) {
  if (notifyActive) {
    notifyActive = false;
  }
  testMode = mode;
  if (mode == TEST_NONE) {
    bool shouldSleep = shouldClockSleep(getCurrentHour24());
    if (shouldSleep) {
      displaySleeping = true;
      suspendDisplay();
      {
        DisplayLock lock;
        display.clearDisplay();
      }
    } else {
      displaySleeping = false;
      forceTimeRedraw();
      resumeDisplay();
    }
    return;
  }

  testStartMs = millis();
  displaySleeping = false;

  if (mode == TEST_EIGHTS) {
    drawAllEights();
    resumeDisplay();
    return;
  }

  uint16_t fillCol = 0;
  if (mode == TEST_RED)        fillCol = display.color565(0x40, 0, 0);
  else if (mode == TEST_GREEN) fillCol = display.color565(0, 0x40, 0);
  else if (mode == TEST_BLUE)  fillCol = display.color565(0, 0, 0x40);

  {
    DisplayLock lock;
    display.fillScreen(fillCol);
  }
  resumeDisplay();
}

// --- Notification Banner Renderer (Adafruit GFX 5x7 @ size 1=5x7, 2=10x14, 3=15x21) ---
void drawNotifyFrame() {
  DisplayLock lock;
  int16_t pitch = 6 * (int16_t)notifySize;
  for (int16_t i = 0; i < notifyTextLen; i++) {
    int16_t cx = notifyX + i * pitch;
    if (cx >= -pitch && cx < 64) {
      display.drawChar(cx, notifyY, (unsigned char)notifyText[i], notifyColor, notifyBg, notifySize);
    }
  }
  // Erase trailing column(s) behind the last character when scrolling left
  if (notifyScrolling) {
    int16_t trailX = notifyX + notifyTextW;
    if (trailX >= 0 && trailX < 64) {
      display.fillRect(trailX, notifyY, notifySize, 8 * notifySize, notifyBg);
    }
  }
}

void endNotification() {
  if (!notifyActive) return;
  notifyActive = false;
  notifyHold = false;
  notifyWakeup = false;
  mqttStateDirty = true;
  if (testMode != TEST_NONE) return;

  bool shouldSleep = shouldClockSleep(getCurrentHour24());
  if (shouldSleep) {
    displaySleeping = true;
    suspendDisplay();
    {
      DisplayLock lock;
      display.clearDisplay();
    }
  } else {
    displaySleeping = false;
    forceTimeRedraw();
    resumeDisplay();
  }
}

void startNotification(const char* text, uint16_t fgColor, uint16_t bgColor,
                       uint16_t durationSec, uint8_t repeatCount,
                       uint16_t scrollSpeedPct, bool centerText,
                       bool hold, bool wakeup, uint8_t textCase,
                       uint8_t fontSize = 2) {
  // Sanitize & map UTF-8 (0xC2/0xC3) to CP437 for Adafruit_GFX built-in 5x7 font
  size_t outLen = 0;
  for (size_t i = 0; text[i] != '\0' && outLen < NOTIFY_MAX_LEN; i++) {
    unsigned char c = (unsigned char)text[i];
    if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    if (c >= 32 && c <= 126) {
      if (textCase == 1 && c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
      notifyText[outLen++] = (char)c;
    } else if ((c == 0xC2 || c == 0xC3) && text[i + 1] != '\0') {
      unsigned char b2 = (unsigned char)text[++i];
      if ((b2 & 0xC0) != 0x80) continue;
      uint16_t cp = (uint16_t)(((c & 0x1F) << 6) | (b2 & 0x3F));
      if (textCase == 1 && cp == 0x00DF) { // ß -> SS
        notifyText[outLen++] = 'S';
        if (outLen < NOTIFY_MAX_LEN) notifyText[outLen++] = 'S';
        continue;
      }
      uint8_t mapped = 0;
      if (textCase == 1) {
        switch (cp) {
          case 0x00E9: case 0x00C9: mapped = 0x90; break; // é/É -> É
          case 0x00E4: case 0x00C4: mapped = 0x8E; break; // ä/Ä -> Ä
          case 0x00F6: case 0x00D6: mapped = 0x99; break; // ö/Ö -> Ö
          case 0x00FC: case 0x00DC: mapped = 0x9A; break; // ü/Ü -> Ü
          case 0x00E5: case 0x00C5: mapped = 0x8F; break; // å/Å -> Å
          case 0x00E7: case 0x00C7: mapped = 0x80; break; // ç/Ç -> Ç
          case 0x00F1: case 0x00D1: mapped = 0xA5; break; // ñ/Ñ -> Ñ
          case 0x00E6: case 0x00C6: mapped = 0x92; break; // æ/Æ -> Æ
          case 0x00E8: case 0x00EA: case 0x00EB:
          case 0x00C8: case 0x00CA: case 0x00CB: mapped = 'E'; break;
          case 0x00E0: case 0x00E1: case 0x00E2:
          case 0x00C0: case 0x00C1: case 0x00C2: mapped = 'A'; break;
          case 0x00EC: case 0x00ED: case 0x00EE: case 0x00EF:
          case 0x00CC: case 0x00CD: case 0x00CE: case 0x00CF: mapped = 'I'; break;
          case 0x00F2: case 0x00F3: case 0x00F4:
          case 0x00D2: case 0x00D3: case 0x00D4: mapped = 'O'; break;
          case 0x00F9: case 0x00FA: case 0x00FB:
          case 0x00D9: case 0x00DA: case 0x00DB: mapped = 'U'; break;
          default: break;
        }
      }
      if (!mapped) {
        switch (cp) {
          case 0x00B0: mapped = 0xF8; break; // °
          case 0x00B1: mapped = 0xF1; break; // ±
          case 0x00B2: mapped = 0xFD; break; // ²
          case 0x00B5: mapped = 0xE6; break; // µ
          case 0x00A3: mapped = 0x9C; break; // £
          case 0x00BD: mapped = 0xAB; break; // ½
          case 0x00BC: mapped = 0xAC; break; // ¼
          case 0x00E9: mapped = 0x82; break; // é
          case 0x00C9: mapped = 0x90; break; // É
          case 0x00E8: mapped = 0x8A; break; // è
          case 0x00EA: mapped = 0x88; break; // ê
          case 0x00EB: mapped = 0x89; break; // ë
          case 0x00E4: mapped = 0x84; break; // ä
          case 0x00C4: mapped = 0x8E; break; // Ä
          case 0x00F6: mapped = 0x94; break; // ö
          case 0x00D6: mapped = 0x99; break; // Ö
          case 0x00FC: mapped = 0x81; break; // ü
          case 0x00DC: mapped = 0x9A; break; // Ü
          case 0x00EF: mapped = 0x8B; break; // ï
          case 0x00E1: mapped = 0xA0; break; // á
          case 0x00E0: mapped = 0x85; break; // à
          case 0x00E2: mapped = 0x83; break; // â
          case 0x00E5: mapped = 0x86; break; // å
          case 0x00C5: mapped = 0x8F; break; // Å
          case 0x00ED: mapped = 0xA1; break; // í
          case 0x00EC: mapped = 0x8D; break; // ì
          case 0x00EE: mapped = 0x8C; break; // î
          case 0x00F3: mapped = 0xA2; break; // ó
          case 0x00F2: mapped = 0x95; break; // ò
          case 0x00F4: mapped = 0x93; break; // ô
          case 0x00FA: mapped = 0xA3; break; // ú
          case 0x00F9: mapped = 0x97; break; // ù
          case 0x00FB: mapped = 0x96; break; // û
          case 0x00E7: mapped = 0x87; break; // ç
          case 0x00C7: mapped = 0x80; break; // Ç
          case 0x00F1: mapped = 0xA4; break; // ñ
          case 0x00D1: mapped = 0xA5; break; // Ñ
          case 0x00DF: mapped = 0xE1; break; // ß
          case 0x00E6: mapped = 0x91; break; // æ
          case 0x00C6: mapped = 0x92; break; // Æ
          case 0x00C8: case 0x00CA: case 0x00CB: mapped = 'E'; break;
          case 0x00C0: case 0x00C1: case 0x00C2: mapped = 'A'; break;
          case 0x00CC: case 0x00CD: case 0x00CE: case 0x00CF: mapped = 'I'; break;
          case 0x00D2: case 0x00D3: case 0x00D4: mapped = 'O'; break;
          case 0x00D9: case 0x00DA: case 0x00DB: mapped = 'U'; break;
          default: break;
        }
      }
      if (mapped) {
        notifyText[outLen++] = (char)mapped;
      }
    }
  }
  notifyText[outLen] = '\0';

  if (outLen == 0) {
    endNotification();
    return;
  }

  // Respect sleep unless wakeup:true
  if (displaySleeping && !wakeup) {
    return;
  }

  if (notifyActive) {
    notifyActive = false;
  }
  if (testMode != TEST_NONE) {
    testMode = TEST_NONE;
  }

  notifySize = (uint8_t)constrain((int)fontSize, 1, 3);
  int16_t pitch = 6 * (int16_t)notifySize;
  notifyTextLen = (int16_t)outLen;
  notifyTextW = notifyTextLen * pitch;
  notifyColor = fgColor;
  notifyBg = bgColor;
  // Center glyph vertically (size 1: y=12, size 2: y=9, size 3: y=5) respecting Y offset
  int baseNotifyY = (32 - 7 * (int)notifySize) / 2;
  int maxNotifyY = 32 - 8 * (int)notifySize;
  notifyY = constrain(baseNotifyY + (int)cfg.offsetY, 0, maxNotifyY);
  notifyDurationMs = (unsigned long)constrain((int)durationSec, 1, 300) * 1000UL;
  notifyRepeatTarget = constrain((int)repeatCount, 0, 20);
  uint16_t pct = constrain((int)scrollSpeedPct, 25, 400);
  notifyStepMs = (uint16_t)constrain((int)(4000 / pct), 15, 120);
  notifyHold = hold;
  notifyWakeup = wakeup;
  notifyPassCount = 0;

  // Fits statically if pixel width (minus trailing 1-scale gap) <= 64
  int16_t inkW = notifyTextW - (int16_t)notifySize;
  bool fitsStatic = (inkW <= 64) && (notifyRepeatTarget == 0);
  notifyScrolling = !fitsStatic;
  if (notifyScrolling) {
    notifyX = 64;
  } else {
    notifyX = centerText ? (int16_t)((64 - inkW) / 2) : 1;
  }

  notifyActive = true;
  displaySleeping = false;
  notifyStartMs = millis();
  notifyLastStepMs = notifyStartMs;

  {
    DisplayLock lock;
    display.fillScreen(notifyBg);
    drawNotifyFrame();
  }
  resumeDisplay();
}

void stepNotification() {
  if (!notifyActive) return;
  unsigned long nowMs = millis();

  if (!notifyScrolling) {
    if (!notifyHold && (nowMs - notifyStartMs >= notifyDurationMs)) {
      endNotification();
    }
    return;
  }

  if (nowMs - notifyLastStepMs < notifyStepMs) return;
  notifyLastStepMs += notifyStepMs;
  if (nowMs - notifyLastStepMs > (unsigned long)notifyStepMs * 2UL) {
    notifyLastStepMs = nowMs;
  }

  notifyX--;
  if (notifyX < -notifyTextW) {
    notifyPassCount++;
    bool done = false;
    if (!notifyHold) {
      if (notifyRepeatTarget > 0) {
        done = (notifyPassCount >= notifyRepeatTarget);
      } else {
        // Complete at least 1 full pass, or keep scrolling until duration expires
        done = (nowMs - notifyStartMs >= notifyDurationMs);
      }
    }
    if (done) {
      endNotification();
      return;
    }
    notifyX = 64;
    {
      DisplayLock lock;
      display.fillScreen(notifyBg);
      drawNotifyFrame();
    }
    return;
  }
  drawNotifyFrame();
}

// --- Zero-Allocation Flat JSON Helpers (no ArduinoJson required) ---
static const char* skipJsonWs(const char* p) {
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
  return p;
}

static const char* skipJsonValue(const char* p) {
  p = skipJsonWs(p);
  if (*p == '"') {
    p++;
    while (*p) {
      if (*p == '\\' && p[1]) { p += 2; continue; }
      if (*p == '"') return p + 1;
      p++;
    }
    return p;
  }
  if (*p == '{' || *p == '[') {
    char open = *p;
    char close = (open == '{') ? '}' : ']';
    int depth = 1;
    p++;
    while (*p && depth > 0) {
      if (*p == '"') {
        p = skipJsonValue(p);
        continue;
      }
      if (*p == open) depth++;
      else if (*p == close) depth--;
      p++;
    }
    return p;
  }
  while (*p && *p != ',' && *p != '}' && *p != ']' &&
         *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
    p++;
  }
  return p;
}

static bool jsonFindValue(const char* json, const char* key, const char*& valStart) {
  const char* p = skipJsonWs(json);
  if (*p != '{') return false;
  p++;
  size_t keyLen = strlen(key);

  while (*p) {
    p = skipJsonWs(p);
    if (*p == '}' || *p == '\0') return false;
    if (*p == ',') { p++; continue; }
    if (*p != '"') return false;

    const char* kStart = p + 1;
    const char* kEnd = kStart;
    while (*kEnd && *kEnd != '"') {
      if (*kEnd == '\\' && kEnd[1]) kEnd += 2;
      else kEnd++;
    }
    if (*kEnd != '"') return false;

    bool match = ((size_t)(kEnd - kStart) == keyLen) && (strncmp(kStart, key, keyLen) == 0);
    p = skipJsonWs(kEnd + 1);
    if (*p != ':') return false;
    p = skipJsonWs(p + 1);

    if (match) {
      valStart = p;
      return true;
    }
    p = skipJsonValue(p);
  }
  return false;
}

static bool jsonGetString(const char* json, const char* key, char* out, size_t outSize) {
  const char* p = nullptr;
  if (!jsonFindValue(json, key, p) || *p != '"') return false;
  p++;
  size_t pos = 0;
  while (*p && *p != '"') {
    char c = *p++;
    if (c == '\\' && *p) {
      char e = *p++;
      switch (e) {
        case '"':  c = '"';  break;
        case '\\': c = '\\'; break;
        case '/':  c = '/';  break;
        case 'n':  c = ' ';  break;
        case 't':  c = ' ';  break;
        case 'r':  continue;
        case 'u': {
          // Decode 4 hex digits; keep ASCII 0020..007E and emit UTF-8 for Latin-1 0080..00FF
          char hex4[5] = {0};
          int h = 0;
          while (h < 4 && isxdigit((unsigned char)*p)) hex4[h++] = *p++;
          unsigned long cp = (h == 4) ? strtoul(hex4, nullptr, 16) : 0;
          if (cp >= 0x80 && cp <= 0xFF) {
            if (pos + 2 < outSize) {
              out[pos++] = (char)(0xC0 | (cp >> 6));
              out[pos++] = (char)(0x80 | (cp & 0x3F));
            }
            continue;
          }
          c = (cp >= 32 && cp <= 126) ? (char)cp : '?';
          break;
        }
        default:   c = e;    break;
      }
    }
    if (pos + 1 < outSize) out[pos++] = c;
  }
  out[pos] = '\0';
  return (*p == '"');
}

static bool jsonGetInt(const char* json, const char* key, long& out) {
  const char* p = nullptr;
  if (!jsonFindValue(json, key, p)) return false;
  if (*p == '"') p++;
  char* endPtr = nullptr;
  long v = strtol(p, &endPtr, 10);
  if (endPtr == p) return false;
  out = v;
  return true;
}

static bool jsonGetBool(const char* json, const char* key, bool& out) {
  const char* p = nullptr;
  if (!jsonFindValue(json, key, p)) return false;
  if (*p == '"') p++;
  if (strncasecmp(p, "true", 4) == 0 || strncasecmp(p, "on", 2) == 0 || *p == '1') {
    out = true;
    return true;
  }
  if (strncasecmp(p, "false", 5) == 0 || strncasecmp(p, "off", 3) == 0 || *p == '0') {
    out = false;
    return true;
  }
  return false;
}

static bool jsonGetColor(const char* json, const char* key,
                         uint8_t& r, uint8_t& g, uint8_t& b, char* hexOut = nullptr) {
  const char* p = nullptr;
  if (!jsonFindValue(json, key, p)) return false;

  if (*p == '"') {
    char buf[16];
    if (!jsonGetString(json, key, buf, sizeof(buf))) return false;
    const char* h = (buf[0] == '#') ? buf + 1 : buf;
    if (strlen(h) != 6) return false;
    for (int i = 0; i < 6; i++) {
      if (!isxdigit((unsigned char)h[i])) return false;
    }
    unsigned long rgb = strtoul(h, nullptr, 16);
    r = (rgb >> 16) & 0xFF;
    g = (rgb >> 8) & 0xFF;
    b = rgb & 0xFF;
    if (hexOut) snprintf_P(hexOut, 8, PSTR("#%02X%02X%02X"), r, g, b);
    return true;
  }

  if (*p == '[') {
    p++;
    long vals[3] = {0, 0, 0};
    for (int i = 0; i < 3; i++) {
      p = skipJsonWs(p);
      char* endPtr = nullptr;
      vals[i] = strtol(p, &endPtr, 10);
      if (endPtr == p) return false;
      p = skipJsonWs(endPtr);
      if (i < 2) {
        if (*p != ',') return false;
        p++;
      }
    }
    if (*p != ']') return false;
    r = (uint8_t)constrain(vals[0], 0L, 255L);
    g = (uint8_t)constrain(vals[1], 0L, 255L);
    b = (uint8_t)constrain(vals[2], 0L, 255L);
    if (hexOut) snprintf_P(hexOut, 8, PSTR("#%02X%02X%02X"), r, g, b);
    return true;
  }

  return false;
}

// --- MQTT Interface (Optional; enabled when cfg.mqttBroker is non-empty) ---
void buildMqttTopic(char* dst, size_t dstSize, const char* suffix) {
  snprintf_P(dst, dstSize, PSTR("%s/%s"), cfg.mqttPrefix, suffix);
}

void publishMqttState() {
  if (!mqttClient.connected()) return;
  char topic[64];
  buildMqttTopic(topic, sizeof(topic), "state");

  char escName[56];
  jsonEscape(cfg.deviceName, escName, sizeof(escName));
  String ip = WiFi.localIP().toString();

  char payload[480];
  snprintf_P(payload, sizeof(payload),
    PSTR("{\"name\":\"%s\",\"fw\":\"%s\",\"ip\":\"%s\",\"rssi\":%d,"
    "\"power\":%s,\"sleeping\":%s,\"color\":\"%s\",\"rainbow\":%s,\"bold\":%s,"
    "\"showSeconds\":%s,\"hour24\":%s,\"leadingZero\":%s,\"blinkColon\":%s,"
    "\"morphStyle\":%u,\"morphDelay\":%u,\"nightEnabled\":%s,"
    "\"nightStart\":%u,\"nightEnd\":%u,\"nightAction\":%u,\"nightColor\":\"%s\","
    "\"offsetX\":%d,\"offsetY\":%d,\"dirty\":%s,\"notifyActive\":%s}"),
    escName, FW_VERSION, ip.c_str(), WiFi.RSSI(),
    manualSleep ? "false" : "true",
    displaySleeping ? "true" : "false",
    cfg.colorHex,
    cfg.rainbowMode ? "true" : "false",
    cfg.boldFont ? "true" : "false",
    cfg.showSeconds ? "true" : "false",
    cfg.hour24 ? "true" : "false",
    cfg.leadingZero ? "true" : "false",
    cfg.blinkColon ? "true" : "false",
    (unsigned)cfg.morphStyle,
    (unsigned)cfg.morphDelay,
    cfg.nightEnabled ? "true" : "false",
    (unsigned)cfg.nightStart,
    (unsigned)cfg.nightEnd,
    (unsigned)cfg.nightAction,
    cfg.nightColorHex,
    (int)cfg.offsetX,
    (int)cfg.offsetY,
    cfg.equals(savedCfg) ? "false" : "true",
    notifyActive ? "true" : "false");

  mqttClient.publish(topic, payload, true);
}

void handleMqttNotifyPayload(const char* payload) {
  const char* p = skipJsonWs(payload);
  if (*p == '\0') {
    endNotification();
    mqttStateDirty = true;
    return;
  }

  // Plain-text fallback when payload is not a JSON object
  if (*p != '{') {
    startNotification(p, getColonColor(), 0, 5, 0, 100, true, false, false, 0);
    mqttStateDirty = true;
    return;
  }

  char textBuf[NOTIFY_MAX_LEN + 1] = "";
  if (!jsonGetString(p, "text", textBuf, sizeof(textBuf)) || textBuf[0] == '\0') {
    endNotification();
    mqttStateDirty = true;
    return;
  }

  uint16_t fg = getColonColor();
  uint8_t r = 0, g = 0, b = 0;
  if (jsonGetColor(p, "color", r, g, b)) {
    fg = display.color565(r, g, b);
  }

  uint16_t bg = 0;
  if (jsonGetColor(p, "background", r, g, b)) {
    bg = display.color565(r, g, b);
  }

  long v = 0;
  uint16_t durationSec = 5;
  if (jsonGetInt(p, "duration", v)) durationSec = (uint16_t)constrain(v, 1L, 300L);

  uint8_t repeatCount = 0;
  if (jsonGetInt(p, "repeat", v)) repeatCount = (uint8_t)constrain(v, 0L, 20L);

  uint16_t scrollSpeed = 100;
  if (jsonGetInt(p, "scrollSpeed", v)) scrollSpeed = (uint16_t)constrain(v, 25L, 400L);

  uint8_t textCase = 0;
  if (jsonGetInt(p, "textCase", v)) textCase = (uint8_t)constrain(v, 0L, 2L);

  uint8_t fontSize = 2;
  if (jsonGetInt(p, "size", v)) fontSize = (uint8_t)constrain(v, 1L, 3L);

  bool centerText = true;
  jsonGetBool(p, "center", centerText);

  bool hold = false;
  jsonGetBool(p, "hold", hold);

  bool wakeup = false;
  jsonGetBool(p, "wakeup", wakeup);

  startNotification(textBuf, fg, bg, durationSec, repeatCount, scrollSpeed, centerText, hold, wakeup, textCase, fontSize);
  mqttStateDirty = true;
}

void triggerDemoMorph();

void handleMqttSetPayload(const char* payload) {
  const char* p = skipJsonWs(payload);
  if (*p != '{') return;

  bool doRevert = false;
  if (jsonGetBool(p, "revert", doRevert) && doRevert) {
    bool tzChanged = (strcmp(cfg.tz, savedCfg.tz) != 0);
    bool ntpChanged = (strcmp(cfg.ntpServer, savedCfg.ntpServer) != 0);
    cfg = savedCfg;
    if (tzChanged) { setenv("TZ", cfg.tz, 1); tzset(); }
    if (ntpChanged) configureNtp();
    if (notifyActive) notifyActive = false;
    if (testMode != TEST_NONE) testMode = TEST_NONE;
    if (clockInitialized) {
      updateNightState(getCurrentHour24());
      if (!displaySleeping) forceTimeRedraw();
    }
    mqttStateDirty = true;
    return;
  }

  bool layoutChanged = false;
  bool ntpChanged = false;
  bool bVal = false;
  long iVal = 0;
  uint8_t r = 0, g = 0, b = 0;
  char sVal[64];

  if (jsonGetString(p, "name", sVal, sizeof(sVal))) {
    sanitizeDeviceName(cfg.deviceName, sizeof(cfg.deviceName), sVal);
  }
  if (jsonGetColor(p, "color", r, g, b, cfg.colorHex)) {
    cfg.rainbowMode = false;
  } else if (jsonGetString(p, "color", sVal, sizeof(sVal)) && strcasecmp(sVal, "rainbow") == 0) {
    cfg.rainbowMode = true;
  }
  if (jsonGetBool(p, "rainbow", bVal)) {
    cfg.rainbowMode = bVal;
  }
  if (jsonGetBool(p, "bold", bVal) || jsonGetBool(p, "boldFont", bVal)) {
    cfg.boldFont = bVal;
  }
  if (jsonGetBool(p, "showSeconds", bVal) || jsonGetBool(p, "sec", bVal)) {
    if (cfg.showSeconds != bVal) {
      cfg.showSeconds = bVal;
      clampOffsets();
      layoutChanged = true;
    }
  }
  if (jsonGetBool(p, "hour24", bVal) || jsonGetBool(p, "h24", bVal)) {
    if (cfg.hour24 != bVal) { cfg.hour24 = bVal; layoutChanged = true; }
  }
  if (jsonGetBool(p, "leadingZero", bVal) || jsonGetBool(p, "lead0", bVal)) {
    if (cfg.leadingZero != bVal) { cfg.leadingZero = bVal; layoutChanged = true; }
  }
  if (jsonGetBool(p, "blinkColon", bVal) || jsonGetBool(p, "blink", bVal)) {
    cfg.blinkColon = bVal;
  }

  // morphStyle accepts integer 0..8 or style name
  if (jsonGetString(p, "morphStyle", sVal, sizeof(sVal)) || jsonGetString(p, "mstyle", sVal, sizeof(sVal))) {
    if      (strcasecmp(sVal, "slide") == 0 || strcasecmp(sVal, "harifun") == 0)          cfg.morphStyle = MORPH_SLIDE;
    else if (strcasecmp(sVal, "scroll") == 0 || strcasecmp(sVal, "scrollup") == 0)       cfg.morphStyle = MORPH_SCROLL;
    else if (strcasecmp(sVal, "scrolldown") == 0 || strcasecmp(sVal, "scroll_down") == 0) cfg.morphStyle = MORPH_SCROLL_DOWN;
    else if (strcasecmp(sVal, "trace") == 0)     cfg.morphStyle = MORPH_TRACE;
    else if (strcasecmp(sVal, "drop") == 0)      cfg.morphStyle = MORPH_DROP;
    else if (strcasecmp(sVal, "dissolve") == 0)  cfg.morphStyle = MORPH_DISSOLVE;
    else if (strcasecmp(sVal, "wipe") == 0)      cfg.morphStyle = MORPH_WIPE;
    else if (strcasecmp(sVal, "spin") == 0)      cfg.morphStyle = MORPH_SPIN;
    else if (strcasecmp(sVal, "none") == 0)      cfg.morphStyle = MORPH_NONE;
  } else if (jsonGetInt(p, "morphStyle", iVal) || jsonGetInt(p, "mstyle", iVal)) {
    cfg.morphStyle = (uint8_t)constrain(iVal, 0L, (long)MORPH_NONE);
  }

  if (jsonGetInt(p, "morphDelay", iVal) || jsonGetInt(p, "morph", iVal)) {
    cfg.morphDelay = (uint16_t)constrain(iVal, 5L, 250L);
  }
  if (jsonGetBool(p, "nightEnabled", bVal) || jsonGetBool(p, "nm_en", bVal)) {
    cfg.nightEnabled = bVal;
  }
  if (jsonGetInt(p, "nightStart", iVal) || jsonGetInt(p, "nm_start", iVal)) {
    cfg.nightStart = (uint8_t)constrain(iVal, 0L, 23L);
  }
  if (jsonGetInt(p, "nightEnd", iVal) || jsonGetInt(p, "nm_end", iVal)) {
    cfg.nightEnd = (uint8_t)constrain(iVal, 0L, 23L);
  }
  if (jsonGetString(p, "nightAction", sVal, sizeof(sVal)) || jsonGetString(p, "nm_act", sVal, sizeof(sVal))) {
    if (strcasecmp(sVal, "color") == 0 || strcmp(sVal, "1") == 0) cfg.nightAction = NIGHT_COLOR;
    else if (strcasecmp(sVal, "off") == 0 || strcmp(sVal, "0") == 0) cfg.nightAction = NIGHT_OFF;
  } else if (jsonGetInt(p, "nightAction", iVal) || jsonGetInt(p, "nm_act", iVal)) {
    cfg.nightAction = (iVal == 1) ? NIGHT_COLOR : NIGHT_OFF;
  }
  if (jsonGetColor(p, "nightColor", r, g, b, cfg.nightColorHex) ||
      jsonGetColor(p, "nm_col", r, g, b, cfg.nightColorHex)) {
    // cfg.nightColorHex updated directly
  }
  if (jsonGetInt(p, "offsetX", iVal)) {
    int8_t nx = (int8_t)constrain(iVal, (long)minOffsetX(), (long)maxOffsetX());
    if (nx != cfg.offsetX) { cfg.offsetX = nx; layoutChanged = true; }
  }
  if (jsonGetInt(p, "offsetY", iVal)) {
    int8_t ny = (int8_t)constrain(iVal, (long)minOffsetY(), (long)maxOffsetY());
    if (ny != cfg.offsetY) { cfg.offsetY = ny; layoutChanged = true; }
  }
  if (jsonGetString(p, "tz", sVal, sizeof(sVal)) && sVal[0] != '\0') {
    if (strcmp(cfg.tz, sVal) != 0) {
      strncpy(cfg.tz, sVal, sizeof(cfg.tz) - 1);
      cfg.tz[sizeof(cfg.tz) - 1] = '\0';
      setenv("TZ", cfg.tz, 1);
      tzset();
      layoutChanged = true;
    }
  }
  if (jsonGetString(p, "ntp", sVal, sizeof(sVal)) || jsonGetString(p, "ntpServer", sVal, sizeof(sVal))) {
    if (strcmp(cfg.ntpServer, sVal) != 0) {
      strncpy(cfg.ntpServer, sVal, sizeof(cfg.ntpServer) - 1);
      cfg.ntpServer[sizeof(cfg.ntpServer) - 1] = '\0';
      ntpChanged = true;
    }
  }
  if (jsonGetBool(p, "power", bVal)) {
    manualSleep = !bVal;
  }
  if (jsonGetBool(p, "sleep", bVal)) {
    manualSleep = bVal;
  }

  if (ntpChanged) configureNtp();

  bool doSave = false;
  if (jsonGetBool(p, "save", doSave) && doSave) {
    saveConfigIfChanged();
    syncHostnameAndMdns();
  }

  if (jsonGetString(p, "testMode", sVal, sizeof(sVal))) {
    if      (strcasecmp(sVal, "r") == 0 || strcasecmp(sVal, "red") == 0)   setTestMode(TEST_RED);
    else if (strcasecmp(sVal, "g") == 0 || strcasecmp(sVal, "green") == 0) setTestMode(TEST_GREEN);
    else if (strcasecmp(sVal, "b") == 0 || strcasecmp(sVal, "blue") == 0)  setTestMode(TEST_BLUE);
    else if (strcmp(sVal, "88") == 0)                                      setTestMode(TEST_EIGHTS);
    else                                                                   setTestMode(TEST_NONE);
  } else {
    bool wasNotify = notifyActive;
    if (notifyActive) notifyActive = false;
    if (testMode != TEST_NONE) testMode = TEST_NONE;
    if (clockInitialized) {
      updateNightState(getCurrentHour24());
      if (!displaySleeping) {
        if (layoutChanged || wasNotify) forceTimeRedraw();
        else applyDisplayStyle();
        bool doDemo = false;
        if (jsonGetBool(p, "demo", doDemo) && doDemo) {
          triggerDemoMorph();
        }
      }
    }
  }

  mqttStateDirty = true;
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  static char msgBuf[512];
  size_t copyLen = (length < sizeof(msgBuf) - 1) ? length : (sizeof(msgBuf) - 1);
  memcpy(msgBuf, payload, copyLen);
  msgBuf[copyLen] = '\0';

  char tNotify[64], tDismiss[64], tSet[64];
  buildMqttTopic(tNotify, sizeof(tNotify), "notify");
  buildMqttTopic(tDismiss, sizeof(tDismiss), "notify/dismiss");
  buildMqttTopic(tSet, sizeof(tSet), "set");

  if (strcmp(topic, tNotify) == 0) {
    handleMqttNotifyPayload(msgBuf);
  } else if (strcmp(topic, tDismiss) == 0) {
    endNotification();
    mqttStateDirty = true;
  } else if (strcmp(topic, tSet) == 0) {
    handleMqttSetPayload(msgBuf);
  }
}

void mqttReconnectNow() {
  if (mqttClient.connected()) {
    mqttClient.disconnect();
  }
  mqttBackoffMs = 5000;
  mqttNextAttemptMs = 0;
}

void mqttLoop() {
  if (!cfg.mqttEnabled || cfg.mqttBroker[0] == '\0' || WiFi.status() != WL_CONNECTED) {
    if (mqttClient.connected()) {
      mqttClient.disconnect();
    }
    return;
  }

  if (mqttClient.connected()) {
    mqttClient.loop();
    if (mqttStateDirty && !(notifyActive && notifyScrolling)) {
      mqttStateDirty = false;
      publishMqttState();
    }
    return;
  }

  // Defer blocking reconnect attempts until any active scrolling banner finishes
  if (notifyActive && notifyScrolling) {
    return;
  }

  unsigned long nowMs = millis();
  if (mqttNextAttemptMs != 0 && (long)(nowMs - mqttNextAttemptMs) < 0) {
    return;
  }

  mqttClient.setServer(cfg.mqttBroker, cfg.mqttPort);
  mqttClient.setCallback(mqttCallback);

  char tAvail[64];
  buildMqttTopic(tAvail, sizeof(tAvail), "availability");

  bool connected = false;
  if (cfg.mqttUser[0] != '\0') {
    connected = mqttClient.connect(mqttClientId, cfg.mqttUser, cfg.mqttPass, tAvail, 0, true, "offline");
  } else {
    connected = mqttClient.connect(mqttClientId, tAvail, 0, true, "offline");
  }

  if (connected) {
    mqttBackoffMs = 5000;
    mqttNextAttemptMs = 0;
    mqttClient.publish(tAvail, "online", true);

    char tSub[64];
    buildMqttTopic(tSub, sizeof(tSub), "notify");
    mqttClient.subscribe(tSub);
    buildMqttTopic(tSub, sizeof(tSub), "notify/dismiss");
    mqttClient.subscribe(tSub);
    buildMqttTopic(tSub, sizeof(tSub), "set");
    mqttClient.subscribe(tSub);

    mqttStateDirty = true;
  } else {
    mqttNextAttemptMs = nowMs + mqttBackoffMs;
    if (mqttBackoffMs < 30000) {
      mqttBackoffMs = min(mqttBackoffMs * 2, 30000UL);
    }
  }
}

// --- Web UI ---
static const char HTML_HEAD_1[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html lang="en"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<link rel="icon" href="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 32 32'%3E%3Crect width='32' height='32' rx='6' fill='%23111317'/%3E%3Cpath fill='none' stroke='%23ef4444' stroke-width='2.6' stroke-linecap='square' stroke-linejoin='miter' d='M4.3 7.3V16H11.2M11.2 7.3V24.7M20.8 7.3H27.7V16H20.8V24.7H27.7'/%3E%3Ccircle cx='16' cy='12' r='1.6' fill='%23e6e9ef'/%3E%3Ccircle cx='16' cy='20' r='1.6' fill='%23e6e9ef'/%3E%3C/svg%3E">
<title>)rawliteral";

static const char HTML_HEAD_2[] PROGMEM = R"rawliteral(</title>
<style>
  :root{--bg:#111317;--card:#1a1d24;--bd:#2c313d;--fg:#e6e9ef;--mut:#8b93a6;--acc:#3b82f6;--ok:#22c55e}
  *{box-sizing:border-box}
  html,body{overflow-x:clip}
  body{margin:0;padding:18px;font-family:system-ui,-apple-system,sans-serif;background:var(--bg);color:var(--fg)}
  .wrap{max-width:440px;margin:0 auto}
  .hdr{display:flex;align-items:center;justify-content:space-between;gap:8px;margin-bottom:4px}
  .title-row{display:flex;align-items:center;gap:6px;min-width:0;flex:1}
  .title-edit{display:flex;align-items:center;gap:6px;min-width:0;flex:1}
  .title-edit input{flex:1;min-width:0;padding:5px 8px;border-radius:6px;border:1px solid var(--acc);background:#12141a;color:var(--fg);font-size:16px;font-weight:600}
  h1{font-size:1.25rem;margin:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
  .icon-btn{padding:3px 7px;border-radius:6px;border:1px solid var(--bd);background:var(--card);color:var(--mut);font-size:.9rem;line-height:1.2;cursor:pointer;flex-shrink:0}
  .icon-btn:hover{color:var(--fg);border-color:var(--acc)}
  .icon-btn.ok{background:var(--acc);border-color:var(--acc);color:#fff}
  .ver{font-size:.75rem;color:var(--mut);background:var(--card);border:1px solid var(--bd);border-radius:999px;padding:2px 8px;flex-shrink:0;text-decoration:none;display:inline-block}
  a.ver:hover{color:var(--fg);border-color:var(--acc)}
  .sub{color:var(--mut);font-size:.85rem;margin-bottom:16px}
  .card{background:var(--card);border:1px solid var(--bd);border-radius:10px;padding:16px;margin-bottom:14px}
  .card-hdr{display:flex;align-items:center;justify-content:space-between;gap:8px;margin-bottom:10px}
  .card h2{font-size:.95rem;margin:0 0 10px;color:var(--fg)}
  .card-hdr h2{margin:0}
  .card h2+label{margin-top:0}
  .badge{font-size:.72rem;padding:2px 8px;border-radius:999px;border:1px solid var(--bd);color:var(--mut);background:#12141a}
  .badge.ok{color:#4ade80;border-color:#166534;background:#052e16}
  .badge.warn{color:#fbbf24;border-color:#78350f;background:#291803}
  .hint{font-size:.76rem;color:var(--mut);margin-top:8px;line-height:1.45;word-break:break-word}
  label{display:block;font-size:.85rem;color:var(--mut);margin:12px 0 5px}
  label:first-child{margin-top:0}
  input[type=text],input[type=password],input[type=number],input[type=time],select{width:100%;min-width:0;padding:9px 10px;border-radius:6px;border:1px solid var(--bd);background:#12141a;color:var(--fg);font-size:16px}
  .row{display:grid;grid-template-columns:1fr 1fr;gap:10px}
  .row3{display:grid;grid-template-columns:1fr 1fr 1fr;gap:10px}
  .row > *,.row3 > *{min-width:0}
  .inline-row{display:flex;gap:8px;align-items:center}
  .inline-row select,.inline-row input{flex:1;min-width:0}
  .inline-row button{padding:9px 12px;border-radius:6px;border:1px solid var(--bd);background:#12141a;color:var(--fg);font-size:.88rem;cursor:pointer;white-space:nowrap}
  .chk{display:flex;align-items:center;gap:10px;color:var(--fg);margin:10px 0;cursor:pointer}
  .chk input{width:18px;height:18px;accent-color:var(--acc)}
  .swatches{display:flex;gap:8px;flex-wrap:wrap;margin-top:8px}
  .sw{width:26px;height:26px;border-radius:50%;border:2px solid var(--bd);cursor:pointer;padding:0}
  .sw.rb{background:conic-gradient(#FF0000,#FFFF00,#00FF00,#00FFFF,#0000FF,#FF00FF,#FF0000)}
  .sw.active{box-shadow:0 0 0 2px var(--bg),0 0 0 4px #fff}
  .color-row{display:flex;gap:10px;align-items:center}
  .color-row input[type=text]{min-width:0}
  input[type=color]{width:54px;height:38px;border:1px solid var(--bd);border-radius:6px;background:none;cursor:pointer;padding:2px}
  .savebar{position:sticky;top:0;z-index:10;background:var(--bg);padding:8px 0 6px;margin:-4px 0 12px;border-bottom:1px solid var(--bd)}
  .savebar-row{display:flex;gap:8px;align-items:stretch}
  button.primary{width:100%;padding:11px;border:0;border-radius:8px;background:var(--acc);color:#fff;font-size:1rem;font-weight:600;cursor:pointer}
  button.primary:disabled{opacity:.45;cursor:not-allowed}
  button.savebtn{flex:1;padding:11px;border:1px solid var(--bd);border-radius:8px;background:var(--card);color:var(--mut);font-size:.98rem;font-weight:600;cursor:pointer;transition:background .15s,color .15s,border-color .15s}
  button.savebtn.dirty{background:#d97706;border-color:#f59e0b;color:#fff}
  button.revertbtn{padding:11px 14px;border:1px solid var(--bd);border-radius:8px;background:var(--card);color:var(--fg);font-size:.92rem;font-weight:600;cursor:pointer;white-space:nowrap}
  .actions{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-top:14px}
  a.sec,button.sec,button.danger{display:block;text-align:center;text-decoration:none;width:100%;padding:9px;border-radius:8px;font-size:.88rem;cursor:pointer}
  a.sec,button.sec{border:1px solid var(--bd);color:var(--fg);background:var(--card)}
  button.danger{border:1px solid #7f1d1d;background:transparent;color:#f87171}
  .dpad{display:grid;grid-template-columns:repeat(3,1fr);gap:8px;max-width:240px;margin:10px auto}
  .dpad button{padding:11px 6px;border-radius:8px;border:1px solid var(--bd);background:#12141a;color:var(--fg);font-size:.92rem;font-weight:600;cursor:pointer}
  .dpad button:active{background:var(--acc);border-color:var(--acc)}
  .rgb{display:grid;grid-template-columns:repeat(3,1fr);gap:8px;margin-top:8px}
  .rgb button{padding:11px 6px;border-radius:8px;border:1px solid var(--bd);color:#fff;font-weight:600;cursor:pointer}
  .rgb .r{background:#b91c1c}
  .rgb .g{background:#15803d}
  .rgb .b{background:#1d4ed8}
  .rgb2{display:grid;grid-template-columns:1fr 1fr;gap:8px;margin-top:8px}
  .rgb2 button{padding:11px 6px;border-radius:8px;border:1px solid var(--bd);background:#12141a;color:var(--fg);font-weight:600;cursor:pointer}
  input[type=file]{width:100%;padding:10px;border-radius:6px;border:1px dashed var(--bd);background:#12141a;color:var(--fg);margin-bottom:12px}
  .fw-msg{font-size:.84rem;padding:9px 11px;border-radius:6px;margin-bottom:12px;border:1px solid var(--bd);background:#12141a;line-height:1.4}
  .fw-msg.ok{color:#4ade80;border-color:#166534;background:#052e16}
  .fw-msg.warn{color:#fbbf24;border-color:#78350f;background:#291803}
  .fw-msg.err{color:#f87171;border-color:#7f1d1d;background:#2a0b0b}
  .pos-readout{text-align:center;color:var(--mut);font-size:.85rem;margin-top:6px}
  .rb-slot{padding:10px 0;border-bottom:1px solid var(--bd)}
  .rb-slot:first-of-type{padding-top:2px}
  .rb-slot:last-of-type{border-bottom:0;padding-bottom:4px}
  .rb-hdr{display:flex;align-items:center;justify-content:space-between;gap:8px;margin-bottom:6px;font-size:.85rem}
  .rb-lbl{display:flex;align-items:center;gap:8px;font-weight:600;color:var(--fg)}
  .rb-dot{width:16px;height:16px;border-radius:50%;border:1px solid #4b5563;flex-shrink:0}
  .rb-hex{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:.78rem;color:var(--mut)}
  .rb-ch{display:grid;grid-template-columns:16px 28px 1fr 28px 22px;gap:6px;align-items:center;margin:4px 0}
  .rb-ch span{font-size:.78rem;font-weight:600;text-align:center}
  .rb-ch .cr{color:#f87171}.rb-ch .cg{color:#4ade80}.rb-ch .cb{color:#60a5fa}
  .rb-ch button{padding:3px 0;border-radius:6px;border:1px solid var(--bd);background:#12141a;color:var(--fg);font-size:.9rem;font-weight:600;cursor:pointer;line-height:1.2}
  .rb-ch input[type=range]{width:100%;margin:0;accent-color:var(--acc)}
  .rb-sum{width:100%;min-height:126px;padding:9px 10px;border-radius:6px;border:1px solid var(--bd);background:#12141a;color:var(--fg);font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:.8rem;line-height:1.45;resize:none}
  details.card{padding:0}
  details.card>summary{list-style:none;display:flex;align-items:center;justify-content:space-between;gap:8px;padding:14px 16px;cursor:pointer;user-select:none}
  details.card>summary::-webkit-details-marker{display:none}
  .sum-title{font-size:.95rem;font-weight:700;color:var(--fg)}
  .sum-right{display:flex;align-items:center;gap:8px;flex-shrink:0}
  .chev{width:14px;height:14px;color:var(--mut);transition:transform .16s ease;flex-shrink:0}
  details[open]>summary .chev{transform:rotate(180deg)}
  .card-body{padding:12px 16px 16px;border-top:1px solid var(--bd)}
  .pw-wrap{position:relative;display:flex;align-items:center}
  .pw-wrap input{padding-right:38px}
  .pw-eye{position:absolute;right:6px;background:none;border:0;color:var(--mut);cursor:pointer;padding:4px;display:flex;align-items:center;justify-content:center;border-radius:4px}
  .pw-eye:hover{color:var(--fg)}
  .kv{display:flex;justify-content:space-between;align-items:baseline;gap:12px;padding:7px 0;border-bottom:1px solid var(--bd);font-size:.84rem}
  .kv:first-of-type{padding-top:2px}
  .kv:last-of-type{border-bottom:0;padding-bottom:2px}
  .kv-k{color:var(--mut);flex-shrink:0}
  .kv-v{color:var(--fg);font-family:ui-monospace,SFMono-Regular,Menlo,monospace;text-align:right;word-break:break-all}
  #toast{text-align:center;font-size:.82rem;color:var(--ok);min-height:1.1em;margin-top:5px}
  .hidden{display:none}
</style></head><body><div class="wrap">
)rawliteral";

void appendHtmlHead(String& out, const char* pageSuffix = nullptr) {
  char escName[128];
  htmlEscape(cfg.deviceName, escName, sizeof(escName));
  out += HTML_HEAD_1;
  out += escName;
  if (pageSuffix && pageSuffix[0]) {
    out += " &mdash; ";
    out += pageSuffix;
  }
  out += HTML_HEAD_2;
}

struct TzPreset {
  const char* label;
  const char* posix;
};

static const TzPreset TZ_PRESETS[] = {
  {"Europe / Amsterdam, Berlin, Paris", "CET-1CEST,M3.5.0,M10.5.0/3"},
  {"Europe / London, Dublin",           "GMT0BST,M3.5.0/1,M10.5.0"},
  {"Europe / Athens, Helsinki",         "EET-2EEST,M3.5.0/3,M10.5.0/4"},
  {"UTC (No DST)",                      "UTC0"},
  {"US / Eastern",                      "EST5EDT,M3.2.0,M11.1.0"},
  {"US / Central",                      "CST6CDT,M3.2.0,M11.1.0"},
  {"US / Mountain",                     "MST7MDT,M3.2.0,M11.1.0"},
  {"US / Pacific",                      "PST8PDT,M3.2.0,M11.1.0"},
  {"Asia / Tokyo (No DST)",             "JST-9"},
  {"Australia / Sydney",                "AEST-10AEDT,M10.1.0,M4.1.0/3"}
};

static const char* MORPH_NAMES[] = {
  "Classic HariFun",
  "Vertical Scroll (Up)",
  "Vertical Scroll (Down)",
  "Segment Trace",
  "Anchored Pixel Drop",
  "Pixel Dissolve",
  "Curtain Wipe",
  "Horizontal Spin",
  "None (Instant)"
};

static const char SVG_CHEV[] PROGMEM =
  "<svg class=\"chev\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2.5\" stroke-linecap=\"round\" stroke-linejoin=\"round\"><polyline points=\"6 9 12 15 18 9\"/></svg>";

static const char SVG_EYE_OPEN[] PROGMEM =
  "<svg width=\"18\" height=\"18\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\" stroke-linecap=\"round\" stroke-linejoin=\"round\"><path d=\"M1 12s4-8 11-8 11 8 11 8-4 8-11 8-11-8-11-8z\"/><circle cx=\"12\" cy=\"12\" r=\"3\"/></svg>";

void handleRoot() {
  if (!requireAuth()) return;
  if (rainbowPreviewOverride) {
    rainbowPreviewOverride = false;
    if (clockInitialized && !displaySleeping && testMode == TEST_NONE && !notifyActive) {
      applyDisplayStyle();
    }
  }
  if (testMode != TEST_NONE) {
    setTestMode(TEST_NONE);
  }
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  HttpResponseBuf res(36864);
  appendHtmlHead(res.body);

  String ipStr = WiFi.localIP().toString();
  time_t now = time(nullptr);
  char timeBuf[128];
  char hmsVal[10] = "12:00:00";
  if (now > 1700000000) {
    struct tm t;
    localtime_r(&now, &t);
    snprintf_P(hmsVal, sizeof(hmsVal), PSTR("%02d:%02d:%02d"), t.tm_hour, t.tm_min, t.tm_sec);
    snprintf_P(timeBuf, sizeof(timeBuf), PSTR("%s (%s) &middot; %s &middot; %s.local"),
             hmsVal, ntpSynced ? "NTP OK" : "No NTP", ipStr.c_str(), mdnsHost);
  } else {
    snprintf_P(timeBuf, sizeof(timeBuf), PSTR("Waiting for NTP... &middot; %s &middot; %s.local"),
             ipStr.c_str(), mdnsHost);
  }

  char esc[260];
  char buf[512];
  htmlEscape(cfg.deviceName, esc, sizeof(esc));

  snprintf_P(buf, sizeof(buf),
           PSTR("<div class=\"hdr\"><div class=\"title-row\" id=\"titleView\">"
           "<h1 id=\"hdrTitle\">%s</h1>"
           "<button type=\"button\" class=\"icon-btn\" onclick=\"startRename()\" title=\"Rename clock\" aria-label=\"Rename clock\">&#9998;</button>"
           "</div>"),
           esc);
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
           PSTR("<div class=\"title-edit hidden\" id=\"titleEdit\">"
           "<input id=\"nameInput\" type=\"text\" maxlength=\"24\" value=\"%s\" onkeydown=\"onNameKey(event)\" onblur=\"finishRename(true)\">"
           "<button type=\"button\" class=\"icon-btn ok\" onmousedown=\"event.preventDefault()\" onclick=\"finishRename(true)\" title=\"Apply\">&#10003;</button>"
           "</div>"),
           esc);
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
             PSTR("<a class=\"ver\" href=\"/info\" title=\"System Info &amp; Diagnostics\">%s</a></div>"
                  "<div class=\"sub\" id=\"subTime\">%s</div>"),
             FW_VERSION, timeBuf);
  res.add(buf);

  if (isWebAuthEnabled() && isBootGraceActive()) {
    snprintf_P(buf, sizeof(buf),
               PSTR("<div class=\"card\" id=\"graceCard\"><div class=\"card-hdr\" style=\"margin-bottom:6px\">"
                    "<h2>Web UI Unlocked</h2><span class=\"badge warn\">%u min left</span></div>"
                    "<div class=\"hint\" style=\"margin:0 0 10px\">Post-boot recovery window active &mdash; no password required for 10 min after power-on.</div>"
                    "<button type=\"button\" class=\"sec\" onclick=\"lockNow()\">Lock Now</button></div>"),
               (unsigned)bootGraceMinutesLeft());
    res.add(buf);
  }

  if (manualSleep) {
    res.add(PSTR(
      "<div class=\"card\" id=\"sleepCard\"><h2>Display Turned Off</h2>"
      "<div class=\"hint\" style=\"margin:0 0 10px\">Display is currently in manual sleep (set via MQTT).</div>"
      "<button type=\"button\" class=\"primary\" onclick=\"wakeDisplay()\">Wake Display</button></div>"
    ));
  }

  if (!ntpSynced) {
    res.add(PSTR(
      "<div class=\"card\"><h2>Set Clock (NTP Unavailable)</h2>"
      "<button type=\"button\" class=\"primary\" onclick=\"syncDeviceTime()\">Sync from Device</button>"
      "<label for=\"manTime\">Manual Time (HH:MM:SS)</label><div class=\"inline-row\">"
    ));
    snprintf_P(buf, sizeof(buf),
             PSTR("<input id=\"manTime\" type=\"time\" step=\"1\" value=\"%s\">"
             "<button type=\"button\" onclick=\"setManualTime()\">Set</button>"
             "</div><div id=\"timeToast\" style=\"text-align:center;font-size:.82rem;color:var(--ok);min-height:1.1em;margin-top:6px\"></div></div>"),
             hmsVal);
    res.add(buf);
  }

  bool isDirty = !cfg.equals(savedCfg);
  res.add(PSTR("<form id=\"cfgForm\" method=\"POST\" action=\"/save\">"));
  snprintf_P(buf, sizeof(buf), PSTR("<input id=\"devName\" type=\"hidden\" name=\"name\" value=\"%s\">"), esc);
  res.add(buf);
  snprintf_P(buf, sizeof(buf),
           PSTR("<div class=\"savebar\"><div class=\"savebar-row\">"
           "<button id=\"saveBtn\" type=\"submit\" class=\"savebtn%s\">%s</button>"
           "<button id=\"revertBtn\" type=\"button\" class=\"revertbtn%s\" onclick=\"revertCfg()\">Revert</button>"
           "</div><div id=\"toast\"></div></div>"),
           isDirty ? " dirty" : "",
           isDirty ? "Save Unsaved Changes" : "Saved",
           isDirty ? "" : " hidden");
  res.add(buf);

  // Display card (expanded by default)
  res.add(PSTR("<details class=\"card\" open><summary><span class=\"sum-title\">Display</span><span class=\"sum-right\">"));
  res.add(SVG_CHEV);
  res.add(PSTR("</span></summary><div class=\"card-body\"><label>Clock Color (live preview)</label><div class=\"color-row\">"));
  snprintf_P(buf, sizeof(buf),
           PSTR("<input id=\"rainbow\" type=\"hidden\" name=\"rainbow\" value=\"%d\">"
           "<input id=\"col\" name=\"color\" type=\"color\" value=\"%s\">"
           "<input id=\"colHex\" type=\"text\" value=\"%s\" maxlength=\"7\" oninput=\"syncHex('col',this.value)\"></div>"),
           cfg.rainbowMode ? 1 : 0, cfg.colorHex, cfg.rainbowMode ? "RAINBOW" : cfg.colorHex);
  res.add(buf);

  res.add(PSTR(
    "<div class=\"swatches\">"
    "<button type=\"button\" class=\"sw\" style=\"background:#FF0000\" onclick=\"setCol('col','colHex','#FF0000')\" title=\"Red\"></button>"
    "<button type=\"button\" class=\"sw\" style=\"background:#00FF00\" onclick=\"setCol('col','colHex','#00FF00')\" title=\"Green\"></button>"
    "<button type=\"button\" class=\"sw\" style=\"background:#0000FF\" onclick=\"setCol('col','colHex','#0000FF')\" title=\"Blue\"></button>"
    "<button type=\"button\" class=\"sw\" style=\"background:#FFFFFF\" onclick=\"setCol('col','colHex','#FFFFFF')\" title=\"White\"></button>"
    "<button type=\"button\" class=\"sw\" style=\"background:#FFFF00\" onclick=\"setCol('col','colHex','#FFFF00')\" title=\"Yellow\"></button>"
    "<button type=\"button\" class=\"sw\" style=\"background:#00FFFF\" onclick=\"setCol('col','colHex','#00FFFF')\" title=\"Cyan\"></button>"
    "<button type=\"button\" class=\"sw\" style=\"background:#FF00FF\" onclick=\"setCol('col','colHex','#FF00FF')\" title=\"Purple\"></button>"
  ));
  snprintf_P(buf, sizeof(buf),
           PSTR("<button id=\"rbSw\" type=\"button\" class=\"sw rb%s\" onclick=\"setRainbow()\" title=\"Rainbow (per-digit)\"></button></div>"),
           cfg.rainbowMode ? " active" : "");
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
           PSTR("<label class=\"chk\" style=\"margin-top:14px\"><input type=\"checkbox\" name=\"h24\" value=\"1\"%s onchange=\"preview()\">24-hour format</label>"),
           cfg.hour24 ? " checked" : "");
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
           PSTR("<label class=\"chk\"><input type=\"checkbox\" name=\"lead0\" value=\"1\"%s onchange=\"preview()\">Show leading zero on hours</label>"),
           cfg.leadingZero ? " checked" : "");
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
           PSTR("<label class=\"chk\"><input type=\"checkbox\" name=\"sec\" value=\"1\"%s onchange=\"preview()\">Show seconds (off = large HH:MM)</label>"),
           cfg.showSeconds ? " checked" : "");
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
           PSTR("<label class=\"chk\"><input type=\"checkbox\" name=\"blink\" value=\"1\"%s onchange=\"preview()\">Blinking colon (1 Hz)</label>"),
           cfg.blinkColon ? " checked" : "");
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
           PSTR("<label class=\"chk\"><input type=\"checkbox\" name=\"bold\" value=\"1\"%s onchange=\"preview()\">Bold clock font</label>"),
           cfg.boldFont ? " checked" : "");
  res.add(buf);

  res.add(PSTR("<label for=\"mstyle\">Morph Animation</label><div class=\"inline-row\"><select id=\"mstyle\" name=\"mstyle\" onchange=\"preview(true)\">"));
  for (size_t i = 0; i < sizeof(MORPH_NAMES) / sizeof(MORPH_NAMES[0]); i++) {
    snprintf_P(buf, sizeof(buf), PSTR("<option value=\"%u\"%s>%s</option>"),
             (unsigned)i, (cfg.morphStyle == i) ? " selected" : "", MORPH_NAMES[i]);
    res.add(buf);
  }
  res.add(PSTR("</select><button type=\"button\" onclick=\"testMorph()\">Test</button></div>"));

  snprintf_P(buf, sizeof(buf),
             PSTR("<label for=\"morph\">Morph step delay (ms, 5-250)</label>"
                  "<input id=\"morph\" name=\"morph\" type=\"number\" min=\"5\" max=\"250\" value=\"%u\" onchange=\"preview()\"></div></details>"),
             cfg.morphDelay);
  res.add(buf);

  // Night Mode card (collapsed by default)
  {
    char nmBadge[16];
    if (cfg.nightEnabled) {
      snprintf_P(nmBadge, sizeof(nmBadge), PSTR("%02u&ndash;%02u"), (unsigned)cfg.nightStart, (unsigned)cfg.nightEnd);
    } else {
      strcpy(nmBadge, "Off");
    }
    snprintf_P(buf, sizeof(buf),
               PSTR("<details class=\"card\"><summary><span class=\"sum-title\">Night Mode</span>"
                    "<span class=\"sum-right\"><span class=\"badge%s\" id=\"nmBadge\">%s</span>"),
               cfg.nightEnabled ? " ok" : "", nmBadge);
    res.add(buf);
    res.add(SVG_CHEV);
    snprintf_P(buf, sizeof(buf),
               PSTR("</span></summary><div class=\"card-body\">"
                    "<label class=\"chk\" style=\"margin-top:0\"><input id=\"nmen\" type=\"checkbox\" name=\"nm_en\" value=\"1\"%s onchange=\"toggleNm();preview()\">Enable Night Mode</label>"
                    "<div id=\"nmBox\"%s><div class=\"row\">"),
               cfg.nightEnabled ? " checked" : "",
               cfg.nightEnabled ? "" : " class=\"hidden\"");
    res.add(buf);
  }

  snprintf_P(buf, sizeof(buf),
             PSTR("<div><label for=\"nms\">Start Hour (0-23)</label>"
                  "<input id=\"nms\" name=\"nm_start\" type=\"number\" min=\"0\" max=\"23\" value=\"%u\" onchange=\"updateNmBadge();preview()\"></div>"),
             cfg.nightStart);
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
             PSTR("<div><label for=\"nme\">End Hour (0-23)</label>"
                  "<input id=\"nme\" name=\"nm_end\" type=\"number\" min=\"0\" max=\"23\" value=\"%u\" onchange=\"updateNmBadge();preview()\"></div></div>"),
             cfg.nightEnd);
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
           PSTR("<label for=\"nma\">Night Mode Action</label><select id=\"nma\" name=\"nm_act\" onchange=\"toggleNmCol();preview()\">"
           "<option value=\"0\"%s>Display Off (Pitch Black)</option>"
           "<option value=\"1\"%s>Color Override</option></select>"),
           cfg.nightAction == NIGHT_OFF ? " selected" : "",
           cfg.nightAction == NIGHT_COLOR ? " selected" : "");
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
           PSTR("<div id=\"nmColBox\"%s><label>Night Color</label><div class=\"color-row\">"
           "<input id=\"ncol\" name=\"nm_col\" type=\"color\" value=\"%s\">"
           "<input id=\"ncolHex\" type=\"text\" value=\"%s\" maxlength=\"7\" oninput=\"syncHex('ncol',this.value)\"></div>"),
           cfg.nightAction == NIGHT_COLOR ? "" : " class=\"hidden\"",
           cfg.nightColorHex, cfg.nightColorHex);
  res.add(buf);

  res.add(PSTR(
    "<div class=\"swatches\">"
    "<button type=\"button\" class=\"sw\" style=\"background:#B00000\" onclick=\"setCol('ncol','ncolHex','#200000')\" title=\"Red (#200000)\"></button>"
    "<button type=\"button\" class=\"sw\" style=\"background:#661010\" onclick=\"setCol('ncol','ncolHex','#100000')\" title=\"Faint Red (#100000)\"></button>"
    "<button type=\"button\" class=\"sw\" style=\"background:#106610\" onclick=\"setCol('ncol','ncolHex','#001000')\" title=\"Faint Green (#001000)\"></button>"
    "<button type=\"button\" class=\"sw\" style=\"background:#183890\" onclick=\"setCol('ncol','ncolHex','#000010')\" title=\"Faint Blue (#000010)\"></button>"
    "</div></div></div></div></details>"
  ));

  // Time & Region card (collapsed by default)
  snprintf_P(buf, sizeof(buf),
             PSTR("<details class=\"card\"><summary><span class=\"sum-title\">Time &amp; Region</span>"
                  "<span class=\"sum-right\"><span class=\"badge%s\" id=\"ntpBadge\">%s</span>"),
             ntpSynced ? " ok" : " warn",
             ntpSynced ? "NTP OK" : "No NTP");
  res.add(buf);
  res.add(SVG_CHEV);
  res.add(PSTR("</span></summary><div class=\"card-body\"><label for=\"tzp\">Timezone</label><div class=\"inline-row\"><select id=\"tzp\" onchange=\"onTzChange()\">"));
  bool matchedPreset = false;
  for (size_t i = 0; i < sizeof(TZ_PRESETS) / sizeof(TZ_PRESETS[0]); i++) {
    bool sel = (strcmp(cfg.tz, TZ_PRESETS[i].posix) == 0);
    if (sel) matchedPreset = true;
    snprintf_P(buf, sizeof(buf), PSTR("<option value=\"%s\"%s>%s</option>"),
             TZ_PRESETS[i].posix, sel ? " selected" : "", TZ_PRESETS[i].label);
    res.add(buf);
  }
  snprintf_P(buf, sizeof(buf), PSTR("<option value=\"__custom\"%s>Custom POSIX TZ...</option></select><button type=\"button\" onclick=\"detectTz()\">Detect</button></div>"),
           matchedPreset ? "" : " selected");
  res.add(buf);

  htmlEscape(cfg.tz, esc, sizeof(esc));
  snprintf_P(buf, sizeof(buf),
           PSTR("<label for=\"tz\">POSIX TZ String</label><input id=\"tz\" name=\"tz\" type=\"text\" value=\"%s\" maxlength=\"47\" onchange=\"onTzInput()\">"),
           esc);
  res.add(buf);

  htmlEscape(cfg.ntpServer, esc, sizeof(esc));
  if (dhcpNtpServer[0] != '\0') {
    snprintf_P(buf, sizeof(buf),
               PSTR("<label for=\"ntp\">NTP Server (DHCP: %s, fallback: pool.ntp.org)</label><input id=\"ntp\" name=\"ntp\" type=\"text\" value=\"%s\" maxlength=\"63\" placeholder=\"DHCP or pool.ntp.org\"></div></details>"),
               dhcpNtpServer, esc);
  } else {
    snprintf_P(buf, sizeof(buf),
               PSTR("<label for=\"ntp\">NTP Server (auto: DHCP or pool.ntp.org)</label><input id=\"ntp\" name=\"ntp\" type=\"text\" value=\"%s\" maxlength=\"63\" placeholder=\"DHCP or pool.ntp.org\"></div></details>"),
               esc);
  }
  res.add(buf);

  // MQTT card (collapsed by default)
  const char* mqttBadgeCls = "";
  const char* mqttBadgeTxt = "Disabled";
  if (cfg.mqttEnabled && cfg.mqttBroker[0] != '\0') {
    if (mqttClient.connected()) {
      mqttBadgeCls = " ok";
      mqttBadgeTxt = "Connected";
    } else {
      mqttBadgeCls = " warn";
      mqttBadgeTxt = "Disconnected";
    }
  }

  snprintf_P(buf, sizeof(buf),
             PSTR("<details class=\"card\"><summary><span class=\"sum-title\">MQTT</span>"
                  "<span class=\"sum-right\"><span class=\"badge%s\" id=\"mqttBadge\">%s</span>"),
             mqttBadgeCls, mqttBadgeTxt);
  res.add(buf);
  res.add(SVG_CHEV);
  snprintf_P(buf, sizeof(buf),
             PSTR("</span></summary><div class=\"card-body\">"
                  "<label class=\"chk\" style=\"margin-top:0\"><input id=\"mqen\" type=\"checkbox\" name=\"mqtt_en\" value=\"1\"%s onchange=\"toggleMq()\">Enable MQTT</label>"
                  "<div id=\"mqBox\"%s style=\"margin-top:10px\">"),
             cfg.mqttEnabled ? " checked" : "",
             cfg.mqttEnabled ? "" : " class=\"hidden\"");
  res.add(buf);

  htmlEscape(cfg.mqttBroker, esc, sizeof(esc));
  snprintf_P(buf, sizeof(buf),
           PSTR("<label for=\"mhost\">Broker Host / IP</label>"
           "<input id=\"mhost\" name=\"mqtt_host\" type=\"text\" value=\"%s\" maxlength=\"63\" placeholder=\"e.g. 10.1.1.10\">"),
           esc);
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
           PSTR("<div class=\"row\"><div><label for=\"mport\">Port</label>"
           "<input id=\"mport\" name=\"mqtt_port\" type=\"number\" min=\"1\" max=\"65535\" value=\"%u\"></div>"),
           (unsigned)cfg.mqttPort);
  res.add(buf);

  htmlEscape(cfg.mqttPrefix, esc, sizeof(esc));
  snprintf_P(buf, sizeof(buf),
           PSTR("<div><label for=\"mtop\">Base Topic</label>"
           "<input id=\"mtop\" name=\"mqtt_topic\" type=\"text\" value=\"%s\" maxlength=\"31\"></div></div>"),
           esc);
  res.add(buf);

  htmlEscape(cfg.mqttUser, esc, sizeof(esc));
  snprintf_P(buf, sizeof(buf),
           PSTR("<div class=\"row\"><div><label for=\"muser\">Username (optional)</label>"
           "<input id=\"muser\" name=\"mqtt_user\" type=\"text\" value=\"%s\" maxlength=\"31\" autocomplete=\"off\"></div>"),
           esc);
  res.add(buf);

  htmlEscape(cfg.mqttPass, esc, sizeof(esc));
  snprintf_P(buf, sizeof(buf),
             PSTR("<div><label for=\"mpass\">Password (optional)</label>"
                  "<div class=\"pw-wrap\"><input id=\"mpass\" name=\"mqtt_pass\" type=\"password\" value=\"%s\" maxlength=\"31\" autocomplete=\"off\">"
                  "<button type=\"button\" class=\"pw-eye\" onclick=\"togglePw('mpass',this)\" title=\"Show password\" aria-label=\"Show password\">"),
             esc);
  res.add(buf);
  res.add(SVG_EYE_OPEN);
  res.add(PSTR("</button></div></div></div></div></div></details>"));

  res.add(PSTR("</form>"));

  // Web UI Access Control card (separate from live-preview settings so password is never echoed)
  {
    const char* authCls = "";
    char authBadge[24] = "Off";
    if (isWebAuthEnabled()) {
      if (isBootGraceActive()) {
        authCls = " warn";
        snprintf_P(authBadge, sizeof(authBadge), PSTR("Unlocked (%um)"), (unsigned)bootGraceMinutesLeft());
      } else {
        authCls = " ok";
        strcpy(authBadge, "Active");
      }
    }
    snprintf_P(buf, sizeof(buf),
               PSTR("<details class=\"card\"><summary><span class=\"sum-title\">Web UI Access Control</span>"
                    "<span class=\"sum-right\"><span class=\"badge%s\">%s</span>"),
               authCls, authBadge);
    res.add(buf);
    res.add(SVG_CHEV);
    snprintf_P(buf, sizeof(buf),
               PSTR("</span></summary><div class=\"card-body\">"
                    "<div class=\"hint\" style=\"margin:0 0 10px\">Username: <b>admin</b> &middot; Power-cycling unlocks 10 min for recovery.</div>"
                    "<label for=\"wpass\">%s (ASCII, max 32 chars)</label>"
                    "<div class=\"pw-wrap\"><input id=\"wpass\" type=\"password\" maxlength=\"32\" autocomplete=\"new-password\" placeholder=\"Enter password to protect Web UI\">"
                    "<button type=\"button\" class=\"pw-eye\" onclick=\"togglePw('wpass',this)\" title=\"Show password\" aria-label=\"Show password\">"),
               isWebAuthEnabled() ? "New Password" : "Password");
    res.add(buf);
    res.add(SVG_EYE_OPEN);
    res.add(PSTR("</button></div>"));
    if (isWebAuthEnabled()) {
      res.add(PSTR(
        "<div class=\"actions\" style=\"margin-top:10px\">"
        "<button type=\"button\" class=\"primary\" style=\"padding:10px;font-size:.92rem\" onclick=\"saveAuth()\">Update Password</button>"
        "<button type=\"button\" class=\"danger\" style=\"padding:10px;font-size:.92rem;font-weight:600\" onclick=\"clearAuth()\">Remove Password</button>"
        "</div>"
      ));
    } else {
      res.add(PSTR(
        "<button type=\"button\" class=\"sec\" style=\"margin-top:10px;font-weight:600\" onclick=\"saveAuth()\">Set Password</button>"
      ));
    }
    res.add(PSTR("<div id=\"authToast\" style=\"text-align:center;font-size:.82rem;color:var(--ok);min-height:1.1em;margin-top:6px\"></div></div></details>"));
  }

  // Secondary actions: Notify, Panel Tools, OTA, Reboot & WiFi Reset
  res.add(PSTR(
    "<div style=\"margin-top:14px\"><a class=\"sec\" href=\"/notify\">Send Message</a></div>"
    "<div class=\"actions\" style=\"margin-top:10px\">"
    "<a class=\"sec\" href=\"/panel\">Panel Test &amp; Shift</a>"
    "<a class=\"sec\" href=\"/update\">Firmware Update (OTA)</a>"
    "</div>"
    "<div class=\"actions\" style=\"margin-top:10px\">"
    "<button id=\"rebootBtn\" type=\"button\" class=\"sec\" onclick=\"rebootClock()\">Reboot Clock</button>"
    "<form method=\"POST\" action=\"/reset-wifi\" style=\"margin:0\" "
    "onsubmit=\"return confirm('Erase WiFi credentials and reboot into setup AP MorphClock (password: MorphClock) at 192.168.4.1?')\">"
    "<button type=\"submit\" class=\"danger\">Reset WiFi</button></form>"
    "</div>"
  ));

  snprintf_P(buf, sizeof(buf), PSTR("<script>var serverDirty=%s;"), isDirty ? "true" : "false");
  res.add(buf);
  res.add(PSTR(
    "var pvTimer=null,cfgForm=document.getElementById('cfgForm'),saveBtn=document.getElementById('saveBtn'),revertBtn=document.getElementById('revertBtn');"
    "function formBody(){return new URLSearchParams(new FormData(cfgForm));}"
    "var savedSnap=serverDirty?null:formBody().toString();"
    "function setDirty(d){saveBtn.classList.toggle('dirty',d);saveBtn.textContent=d?'Save Unsaved Changes':'Saved';revertBtn.classList.toggle('hidden',!d);}"
    "function revertCfg(){var t=document.getElementById('toast');t.textContent='Reverting...';"
    "fetch('/revert',{method:'POST'}).then(function(){location.reload();}).catch(function(){t.textContent='Revert failed';});}"
    "function checkDirty(){setDirty(savedSnap===null||formBody().toString()!==savedSnap);}"
    "cfgForm.addEventListener('input',checkDirty);"
    "cfgForm.addEventListener('change',checkDirty);"
    "function preview(runDemo,refreshTime){checkDirty();clearTimeout(pvTimer);pvTimer=setTimeout(function(){"
    "var b=formBody();if(runDemo)b.set('demo','1');"
    "fetch('/preview',{method:'POST',body:b}).then(function(){if(refreshTime)refreshStatus();}).catch(function(){});"
    "},80);}"
    "function testMorph(){preview(true);}"
    "function onTzChange(){var s=document.getElementById('tzp');if(s.value!=='__custom'){document.getElementById('tz').value=s.value;preview(false,true);}}"
    "function onTzInput(){var v=document.getElementById('tz').value.trim(),s=document.getElementById('tzp'),found=false;"
    "for(var i=0;i<s.options.length;i++){if(s.options[i].value===v&&v!=='__custom'){s.selectedIndex=i;found=true;break;}}"
    "if(!found)s.value='__custom';if(v)preview(false,true);}"
    "function tzFmtOff(m){var sg=m<0?'-':'',a=Math.abs(m),h=Math.floor(a/60),mn=a%60;return mn?(sg+h+':'+(mn<10?'0':'')+mn):(sg+h);}"
    "function tzRule(ts,ob){var d=new Date(ts-ob*60000),y=d.getUTCFullYear(),m=d.getUTCMonth()+1,dy=d.getUTCDate(),dw=d.getUTCDay();"
    "var dim=new Date(Date.UTC(y,m,0)).getUTCDate(),w=(dy+7>dim)?5:(Math.floor((dy-1)/7)+1);"
    "var hr=d.getUTCHours(),mn=d.getUTCMinutes(),r='M'+m+'.'+w+'.'+dw;"
    "if(mn)r+='/'+hr+':'+(mn<10?'0':'')+mn;else if(hr!==2)r+='/'+hr;return r;}"
    "function tzNorm(p){return p.replace(/[A-Za-z]+(?=[-+0-9,]|$)/g,'');}"
    "function detectTz(){var yr=new Date().getUTCFullYear(),t=Date.UTC(yr,0,1),end=Date.UTC(yr+1,0,1),tr=[],po=new Date(t).getTimezoneOffset();"
    "while(t<end){var nx=Math.min(t+86400000,end),co=new Date(nx).getTimezoneOffset();"
    "if(co!==po){var lo=t,hi=nx;while(hi-lo>60000){var mid=Math.floor((lo+hi)/120000)*60000;if(mid<=lo)mid=lo+60000;"
    "if(new Date(mid).getTimezoneOffset()===po)lo=mid;else hi=mid;}tr.push([hi,po,co]);po=co;}t=nx;}"
    "var posix='';if(tr.length<2){var o=new Date(Date.UTC(yr,0,1)).getTimezoneOffset();posix=o===0?'UTC0':'STD'+tzFmtOff(o);}"
    "else{var so=Math.max(tr[0][1],tr[1][1]),doff=Math.min(tr[0][1],tr[1][1]),st=null,en=null;"
    "for(var i=0;i<tr.length;i++){if(tr[i][2]<tr[i][1])st=tr[i];else if(tr[i][2]>tr[i][1])en=tr[i];}"
    "posix=(st&&en)?('STD'+tzFmtOff(so)+(so-doff===60?'DST':'DST'+tzFmtOff(doff))+','+tzRule(st[0],st[1])+','+tzRule(en[0],en[1])):('STD'+tzFmtOff(so));}"
    "var s=document.getElementById('tzp'),inp=document.getElementById('tz'),norm=tzNorm(posix),matched=false;"
    "for(var i=0;i<s.options.length;i++){var ov=s.options[i].value;if(ov!=='__custom'&&tzNorm(ov)===norm){s.selectedIndex=i;inp.value=ov;matched=true;break;}}"
    "if(!matched){s.value='__custom';inp.value=posix;}"
    "preview(false,true);var tm=document.getElementById('toast');if(tm){tm.textContent='Detected: '+inp.value;setTimeout(function(){tm.textContent='';},2500);}}"
    "function clearRainbow(){document.getElementById('rainbow').value='0';document.getElementById('rbSw').classList.remove('active');}"
    "function setRainbow(){document.getElementById('rainbow').value='1';document.getElementById('rbSw').classList.add('active');document.getElementById('colHex').value='RAINBOW';preview();}"
    "function setCol(id,hexId,c){if(id==='col')clearRainbow();document.getElementById(id).value=c;document.getElementById(hexId).value=c;preview();}"
    "document.getElementById('col').addEventListener('input',function(e){clearRainbow();document.getElementById('colHex').value=e.target.value.toUpperCase();preview();});"
    "document.getElementById('ncol').addEventListener('input',function(e){document.getElementById('ncolHex').value=e.target.value.toUpperCase();preview();});"
    "function syncHex(id,v){if(id==='col'&&v.trim().toUpperCase()==='RAINBOW'){setRainbow();return;}if(/^#[0-9a-fA-F]{6}$/.test(v)){if(id==='col')clearRainbow();document.getElementById(id).value=v;preview();}}"
    "function pad2(n){n=parseInt(n,10);if(isNaN(n)||n<0)n=0;if(n>23)n=23;return n<10?'0'+n:''+n;}"
    "function updateNmBadge(){var b=document.getElementById('nmBadge'),on=document.getElementById('nmen').checked;"
    "if(!b)return;b.className='badge'+(on?' ok':'');b.textContent=on?(pad2(document.getElementById('nms').value)+'\u2013'+pad2(document.getElementById('nme').value)):'Off';}"
    "function toggleNm(){document.getElementById('nmBox').classList.toggle('hidden',!document.getElementById('nmen').checked);updateNmBadge();}"
    "function toggleNmCol(){document.getElementById('nmColBox').classList.toggle('hidden',document.getElementById('nma').value!=='1');}"
    "function toggleMq(){document.getElementById('mqBox').classList.toggle('hidden',!document.getElementById('mqen').checked);checkDirty();}"
    "function togglePw(id,btn){var inp=document.getElementById(id),show=(inp.type==='password');inp.type=show?'text':'password';"
    "btn.setAttribute('aria-label',show?'Hide password':'Show password');btn.title=show?'Hide password':'Show password';"
    "btn.innerHTML=show"
    "?'<svg width=\"18\" height=\"18\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\" stroke-linecap=\"round\" stroke-linejoin=\"round\"><path d=\"M17.94 17.94A10.07 10.07 0 0 1 12 20c-7 0-11-8-11-8a18.45 18.45 0 0 1 5.06-5.94\"/><path d=\"M9.9 4.24A9.12 9.12 0 0 1 12 4c7 0 11 8 11 8a18.5 18.5 0 0 1-2.16 3.19\"/><line x1=\"1\" y1=\"1\" x2=\"23\" y2=\"23\"/></svg>'"
    ":'<svg width=\"18\" height=\"18\" viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\" stroke-linecap=\"round\" stroke-linejoin=\"round\"><path d=\"M1 12s4-8 11-8 11 8 11 8-4 8-11 8-11-8-11-8z\"/><circle cx=\"12\" cy=\"12\" r=\"3\"/></svg>';}"
    "var renaming=false;"
    "function startRename(){if(renaming)return;renaming=true;"
    "var inp=document.getElementById('nameInput');"
    "inp.value=document.getElementById('devName').value;"
    "document.getElementById('titleView').classList.add('hidden');"
    "document.getElementById('titleEdit').classList.remove('hidden');"
    "inp.focus();inp.select();}"
    "function finishRename(apply){if(!renaming)return;renaming=false;"
    "var inp=document.getElementById('nameInput');"
    "if(apply){var v=inp.value.trim();if(!v)v='Morphing Clock';"
    "document.getElementById('devName').value=v;"
    "document.getElementById('hdrTitle').textContent=v;"
    "document.title=v;checkDirty();}"
    "document.getElementById('titleEdit').classList.add('hidden');"
    "document.getElementById('titleView').classList.remove('hidden');}"
    "function onNameKey(e){if(e.key==='Enter'){e.preventDefault();finishRename(true);}else if(e.key==='Escape'){e.preventDefault();finishRename(false);}}"
    "function refreshStatus(){fetch('/status').then(function(r){return r.json();}).then(function(s){"
    "var sub=document.getElementById('subTime');"
    "if(sub&&s.time&&s.time!=='--:--:--'){sub.textContent=s.time+' ('+(s.ntp?'NTP OK':'No NTP')+') \u00b7 '+s.ip+' \u00b7 '+(s.host||'morphclock')+'.local';}"
    "var b=document.getElementById('mqttBadge');"
    "if(b){b.className='badge'+(s.mqtt==='connected'?' ok':(s.mqtt==='disconnected'?' warn':''));"
    "b.textContent=s.mqtt==='connected'?'Connected':(s.mqtt==='disconnected'?'Disconnected':'Disabled');}"
    "var nb=document.getElementById('ntpBadge');"
    "if(nb){nb.className='badge '+(s.ntp?'ok':'warn');nb.textContent=s.ntp?'NTP OK':'No NTP';}"
    "}).catch(function(){});}"
    "function waitOnline(graceMs,maxMs,onWait,onTimeout){"
    "var start=Date.now();"
    "function poll(){"
    "if(Date.now()-start>maxMs){if(onTimeout)onTimeout();return;}"
    "if(onWait)onWait();"
    "var ac=(typeof AbortController!=='undefined')?new AbortController():null;"
    "var tm=ac?setTimeout(function(){ac.abort();},2000):null;"
    "fetch('/status?_='+Date.now(),ac?{cache:'no-store',signal:ac.signal}:{cache:'no-store'})"
    ".then(function(r){if(tm)clearTimeout(tm);if(r.ok){location.replace('/');}else{setTimeout(poll,1500);}})"
    ".catch(function(){if(tm)clearTimeout(tm);setTimeout(poll,1500);});}"
    "setTimeout(poll,graceMs);}"
    "function rebootClock(){var b=document.getElementById('rebootBtn'),t=document.getElementById('toast');"
    "if(b){b.disabled=true;b.textContent='Rebooting...';}if(t)t.textContent='Rebooting clock...';"
    "function startWait(){waitOnline(3000,30000,"
    "function(){if(t)t.textContent='Waiting for clock to come back online...';},"
    "function(){if(b){b.disabled=false;b.textContent='Reboot Clock';}if(t)t.textContent='Still offline \u2014 check clock or reload manually.';});}"
    "fetch('/reboot',{method:'POST'}).then(startWait).catch(startWait);}"
    "function lockNow(){var t=document.getElementById('toast');"
    "fetch('/auth/lock',{method:'POST'}).then(function(r){return r.text();}).then(function(msg){"
    "if(t)t.textContent=msg;setTimeout(function(){location.reload();},400);"
    "}).catch(function(){if(t)t.textContent='Lock failed';});}"
    "function saveAuth(){var p=document.getElementById('wpass').value,t=document.getElementById('authToast');"
    "if(!p){if(t){t.style.color='#f87171';t.textContent='Enter a password first';}return;}"
    "if(!/^[\x20-\x7E]+$/.test(p)){if(t){t.style.color='#f87171';t.textContent='Use printable ASCII characters only';}return;}"
    "if(t){t.style.color='var(--ok)';t.textContent='Saving...';}"
    "fetch('/auth',{method:'POST',body:new URLSearchParams({pass:p})}).then(function(r){return r.text().then(function(m){return {ok:r.ok,m:m};});})"
    ".then(function(x){if(t){t.style.color=x.ok?'var(--ok)':'#f87171';t.textContent=x.m;}if(x.ok)setTimeout(function(){location.reload();},600);})"
    ".catch(function(){if(t){t.style.color='#f87171';t.textContent='Save failed';}});}"
    "function clearAuth(){if(!confirm('Remove Web UI password and allow open LAN access?'))return;"
    "var t=document.getElementById('authToast');if(t)t.textContent='Removing...';"
    "fetch('/auth',{method:'POST',body:new URLSearchParams({clear:'1'})}).then(function(r){return r.text();})"
    ".then(function(m){if(t)t.textContent=m;setTimeout(function(){location.reload();},500);})"
    ".catch(function(){if(t)t.textContent='Remove failed';});}"
    "function wakeDisplay(){var t=document.getElementById('toast');"
    "fetch('/wake',{method:'POST'}).then(function(r){return r.text();}).then(function(msg){"
    "var c=document.getElementById('sleepCard');if(c)c.remove();"
    "if(t){t.textContent=msg;setTimeout(function(){t.textContent='';},2500);}"
    "}).catch(function(){if(t)t.textContent='Wake failed';});}"
    "function syncDeviceTime(){var t=document.getElementById('timeToast');if(t)t.textContent='Syncing...';"
    "var ep=Math.floor(Date.now()/1000);"
    "fetch('/settime',{method:'POST',body:new URLSearchParams({epoch:ep})}).then(function(r){return r.text();}).then(function(msg){"
    "refreshStatus();if(t){t.textContent=msg;setTimeout(function(){t.textContent='';},2500);}"
    "}).catch(function(){if(t)t.textContent='Sync failed';});}"
    "function setManualTime(){var t=document.getElementById('timeToast');var v=document.getElementById('manTime').value;"
    "if(!v)return;if(t)t.textContent='Setting...';"
    "fetch('/settime',{method:'POST',body:new URLSearchParams({hms:v})}).then(function(r){return r.text();}).then(function(msg){"
    "refreshStatus();if(t){t.textContent=msg;setTimeout(function(){t.textContent='';},2500);}"
    "}).catch(function(){if(t)t.textContent='Set failed';});}"
    "cfgForm.addEventListener('submit',function(e){"
    "e.preventDefault();var t=document.getElementById('toast');t.textContent='Saving...';"
    "fetch('/save',{method:'POST',body:formBody()}).then(function(r){return r.text();}).then(function(msg){"
    "savedSnap=formBody().toString();setDirty(false);"
    "t.textContent=msg;setTimeout(function(){t.textContent='';},2500);"
    "setTimeout(refreshStatus,1200);setTimeout(refreshStatus,3500);"
    "}).catch(function(){t.textContent='Save failed';});"
    "});"
    "</script></div></body></html>"
  ));
  res.send(200, "text/html");
}

bool parseHttpBool(const char* name, bool defaultVal) {
  if (!server.hasArg(name)) return defaultVal;
  String v = server.arg(name);
  v.trim();
  v.toLowerCase();
  if (v.length() == 0 || v == "1" || v == "true" || v == "yes" || v == "on") return true;
  if (v == "0" || v == "false" || v == "no" || v == "off") return false;
  return defaultVal;
}

const char* applyHttpNotifyArgs(String* outText = nullptr) {
  if (parseHttpBool("dismiss", false)) {
    endNotification();
    mqttStateDirty = true;
    return "Notification dismissed";
  }

  String textArg = server.hasArg("text") ? server.arg("text") : "";
  textArg.trim();
  if (outText) *outText = textArg;

  if (textArg.length() == 0) {
    endNotification();
    mqttStateDirty = true;
    return "Notification dismissed";
  }

  uint16_t fg = getColonColor();
  if (server.hasArg("color")) {
    parseFlexHexColor(server.arg("color"), fg);
  }

  uint16_t bg = 0;
  if (server.hasArg("background")) {
    parseFlexHexColor(server.arg("background"), bg);
  } else if (server.hasArg("bg")) {
    parseFlexHexColor(server.arg("bg"), bg);
  }

  uint16_t durationSec = 5;
  if (server.hasArg("duration")) {
    durationSec = (uint16_t)constrain(server.arg("duration").toInt(), 1L, 300L);
  }

  uint8_t repeatCount = 0;
  if (server.hasArg("repeat")) {
    repeatCount = (uint8_t)constrain(server.arg("repeat").toInt(), 0L, 20L);
  }

  uint16_t scrollSpeed = 100;
  if (server.hasArg("scrollSpeed")) {
    scrollSpeed = (uint16_t)constrain(server.arg("scrollSpeed").toInt(), 25L, 400L);
  } else if (server.hasArg("speed")) {
    scrollSpeed = (uint16_t)constrain(server.arg("speed").toInt(), 25L, 400L);
  }

  uint8_t textCase = 0;
  if (server.hasArg("textCase")) {
    textCase = (uint8_t)constrain(server.arg("textCase").toInt(), 0L, 2L);
  } else if (server.hasArg("case")) {
    textCase = (uint8_t)constrain(server.arg("case").toInt(), 0L, 2L);
  }

  uint8_t fontSize = 2;
  if (server.hasArg("size")) {
    fontSize = (uint8_t)constrain(server.arg("size").toInt(), 1L, 3L);
  }

  bool centerText = parseHttpBool("center", true);
  bool hold = parseHttpBool("hold", false);
  bool wakeup = server.hasArg("wakeup") ? parseHttpBool("wakeup", false)
                                        : parseHttpBool("wake", false);

  if (displaySleeping && !wakeup) {
    return "Display is sleeping (enable Wake or pass wakeup=1)";
  }

  startNotification(textArg.c_str(), fg, bg, durationSec, repeatCount,
                    scrollSpeed, centerText, hold, wakeup, textCase, fontSize);
  mqttStateDirty = true;
  return notifyActive ? "Message sent" : "Notification dismissed";
}

void handleNotifyPost() {
  if (!requireAuth()) return;
  const char* msg = applyHttpNotifyArgs();
  server.send(200, "text/plain", msg);
}

void handleNotifyDismiss() {
  if (!requireAuth()) return;
  endNotification();
  mqttStateDirty = true;
  server.send(200, "text/plain", "Notification dismissed");
}

void handleNotifyPage() {
  if (!requireAuth()) return;
  const char* statusMsg = "";
  String prefillText = "";
  if (server.hasArg("dismiss") || server.hasArg("text")) {
    statusMsg = applyHttpNotifyArgs(&prefillText);
  }

  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  HttpResponseBuf res(16384);
  appendHtmlHead(res.body, "Notify");

  const char* defHex = (clockInitialized && isNightColorActive())
                         ? cfg.nightColorHex
                         : (cfg.rainbowMode ? "#FFFFFF" : cfg.colorHex);

  char escText[320];
  htmlEscape(prefillText.c_str(), escText, sizeof(escText));

  char buf[512];
  snprintf_P(buf, sizeof(buf),
           PSTR("<div class=\"hdr\"><h1>Send Message</h1><span class=\"ver\">%s</span></div>"
           "<div class=\"sub\">Display a temporary message or trigger via HTTP.</div>"),
           FW_VERSION);
  res.add(buf);

  res.add(PSTR("<div class=\"card\"><form id=\"nf\" method=\"POST\" action=\"/notify\">"
                       "<label for=\"ntxt\">Message (max 160 chars)</label>"));
  snprintf_P(buf, sizeof(buf),
           PSTR("<input id=\"ntxt\" name=\"text\" type=\"text\" maxlength=\"160\" value=\"%s\" "
           "placeholder=\"e.g. Dinner is ready\" autocomplete=\"off\" autofocus>"),
           escText);
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
           PSTR("<label>Text Color</label><div class=\"color-row\">"
           "<input id=\"mcol\" name=\"color\" type=\"color\" value=\"%s\">"
           "<input id=\"mcolHex\" type=\"text\" value=\"%s\" maxlength=\"7\" oninput=\"syncHex(this.value)\"></div>"),
           defHex, defHex);
  res.add(buf);

  res.add(PSTR(
    "<div class=\"swatches\">"
    "<button type=\"button\" class=\"sw\" style=\"background:#FF0000\" onclick=\"setCol('#FF0000')\" title=\"Red\"></button>"
    "<button type=\"button\" class=\"sw\" style=\"background:#00FF00\" onclick=\"setCol('#00FF00')\" title=\"Green\"></button>"
    "<button type=\"button\" class=\"sw\" style=\"background:#0000FF\" onclick=\"setCol('#0000FF')\" title=\"Blue\"></button>"
    "<button type=\"button\" class=\"sw\" style=\"background:#FFFFFF\" onclick=\"setCol('#FFFFFF')\" title=\"White\"></button>"
    "<button type=\"button\" class=\"sw\" style=\"background:#FFFF00\" onclick=\"setCol('#FFFF00')\" title=\"Yellow\"></button>"
    "<button type=\"button\" class=\"sw\" style=\"background:#00FFFF\" onclick=\"setCol('#00FFFF')\" title=\"Cyan\"></button>"
    "<button type=\"button\" class=\"sw\" style=\"background:#FF00FF\" onclick=\"setCol('#FF00FF')\" title=\"Purple\"></button>"
    "</div>"
    "<label for=\"nsize\">Font Size</label>"
    "<select id=\"nsize\" name=\"size\">"
    "<option value=\"1\">Small (1 &middot; 5x7, up to 10 static chars)</option>"
    "<option value=\"2\" selected>Normal (2 &middot; 10x14, up to 5 static chars)</option>"
    "<option value=\"3\">Large (3 &middot; 15x21, up to 3 static chars)</option>"
    "</select>"
    "<div class=\"row3\" style=\"margin-top:4px\">"
    "<div><label for=\"ndur\">Duration (s)</label><input id=\"ndur\" name=\"duration\" type=\"number\" min=\"1\" max=\"300\" value=\"5\" title=\"1-300 seconds\"></div>"
    "<div><label for=\"nrep\">Repeats</label><input id=\"nrep\" name=\"repeat\" type=\"number\" min=\"0\" max=\"20\" value=\"0\" title=\"0 = auto, 1-20 passes\"></div>"
    "<div><label for=\"nspd\">Speed (%)</label><input id=\"nspd\" name=\"speed\" type=\"number\" min=\"25\" max=\"400\" value=\"100\" title=\"25-400% (100 = default)\"></div>"
    "</div>"
    "<div class=\"hint\">Repeats: 0 = auto &middot; Speed: 25-400% (100 = normal)</div>"
    "<label class=\"chk\"><input type=\"checkbox\" name=\"hold\" value=\"1\">Hold until cleared</label>"
    "<label class=\"chk\"><input type=\"checkbox\" name=\"wakeup\" value=\"1\">Wake display if sleeping</label>"
    "<div class=\"actions\">"
    "<button type=\"submit\" class=\"primary\" style=\"padding:10px;font-size:.92rem\">Send Message</button>"
    "<button type=\"button\" class=\"sec\" style=\"padding:10px;font-size:.92rem;font-weight:600\" onclick=\"clearMsg()\">Clear Active</button>"
    "</div>"
  ));

  snprintf_P(buf, sizeof(buf), PSTR("<div id=\"toast\">%s</div></form></div>"), statusMsg);
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
           PSTR("<div class=\"card\"><h2>HTTP Trigger</h2>"
           "<div class=\"hint\" style=\"margin-top:0;word-break:break-all\">"
           "GET <b>http://%s.local/notify?text=Dinner%%20is%%20ready</b><br>"
           "Optional params: <code>size=1</code> (1-3), <code>color=00FF00</code>, <code>bg=100000</code>, "
           "<code>duration=10</code>, <code>repeat=2</code>, <code>speed=120</code>, "
           "<code>hold=1</code>, <code>wakeup=1</code>, <code>dismiss=1</code>."
           "</div></div>"),
           mdnsHost);
  res.add(buf);

  res.add(PSTR(
    "<div style=\"margin-top:14px\"><a class=\"sec\" href=\"/\">&larr; Back to Settings</a></div>"
    "<script>"
    "if(location.search&&window.history&&history.replaceState){history.replaceState(null,'','/notify');}"
    "var nf=document.getElementById('nf'),t=document.getElementById('toast'),tmr=null;"
    "function showToast(m){t.textContent=m;clearTimeout(tmr);tmr=setTimeout(function(){t.textContent='';},3000);}"
    "if(t.textContent){tmr=setTimeout(function(){t.textContent='';},3000);}"
    "function setCol(c){document.getElementById('mcol').value=c;document.getElementById('mcolHex').value=c;}"
    "document.getElementById('mcol').addEventListener('input',function(e){document.getElementById('mcolHex').value=e.target.value.toUpperCase();});"
    "function syncHex(v){if(/^#[0-9a-fA-F]{6}$/.test(v)){document.getElementById('mcol').value=v;}}"
    "nf.addEventListener('submit',function(e){e.preventDefault();showToast('Sending...');"
    "fetch('/notify',{method:'POST',body:new URLSearchParams(new FormData(nf))})"
    ".then(function(r){return r.text();}).then(showToast).catch(function(){showToast('Send failed');});});"
    "function clearMsg(){showToast('Clearing...');"
    "fetch('/notify/dismiss',{method:'POST'}).then(function(r){return r.text();}).then(showToast)"
    ".catch(function(){showToast('Clear failed');});}"
    "</script></div></body></html>"
  ));
  res.send(200, "text/html");
}

void handlePanelPage() {
  if (!requireAuth()) return;
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  HttpResponseBuf res(14336);
  appendHtmlHead(res.body, "Panel");

  char buf[512];
  bool posDirty = (cfg.offsetX != savedCfg.offsetX || cfg.offsetY != savedCfg.offsetY);
  snprintf_P(buf, sizeof(buf),
           PSTR("<div class=\"hdr\"><h1>Panel Test &amp; Shift</h1><span class=\"ver\">%s</span></div>"
           "<div class=\"sub\">Check for bad pixels and nudge the clock position.</div>"),
           FW_VERSION);
  res.add(buf);
  snprintf_P(buf, sizeof(buf),
           PSTR("<div class=\"savebar\"><div class=\"savebar-row\">"
           "<button id=\"saveBtn\" type=\"button\" class=\"savebtn%s\" onclick=\"savePos()\">%s</button>"
           "<button id=\"revertBtn\" type=\"button\" class=\"revertbtn%s\" onclick=\"revertPos()\">Revert</button>"
           "</div><div id=\"toast\"></div></div>"),
           posDirty ? " dirty" : "",
           posDirty ? "Save Position Changes" : "Position Saved",
           posDirty ? "" : " hidden");
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
           PSTR("<div class=\"card\"><h2>Pixel &amp; Layout Test</h2>"
           "<div class=\"rgb\">"
           "<button type=\"button\" class=\"r\" onclick=\"runTest('r')\">Red</button>"
           "<button type=\"button\" class=\"g\" onclick=\"runTest('g')\">Green</button>"
           "<button type=\"button\" class=\"b\" onclick=\"runTest('b')\">Blue</button>"
           "</div>"
           "<div class=\"rgb2\">"
           "<button type=\"button\" onclick=\"runTest('88')\">%s</button>"
           "<button type=\"button\" onclick=\"runTest('off')\">Back to Clock</button>"
           "</div></div>"),
           cfg.showSeconds ? "88:88:88" : "88:88");
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
           PSTR("<div class=\"card\"><h2>Clock Position Shift (%s)</h2>"),
           cfg.showSeconds ? "HH:MM:SS" : "Large HH:MM");
  res.add(buf);
  res.add(PSTR(
    "<div class=\"dpad\">"
    "<div></div><button type=\"button\" onclick=\"nudge(0,-1)\">Up</button><div></div>"
    "<button type=\"button\" onclick=\"nudge(-1,0)\">Left</button>"
    "<button type=\"button\" onclick=\"nudge(0,0,true)\">Center</button>"
    "<button type=\"button\" onclick=\"nudge(1,0)\">Right</button>"
    "<div></div><button type=\"button\" onclick=\"nudge(0,1)\">Down</button><div></div>"
    "</div>"
  ));
  snprintf_P(buf, sizeof(buf),
           PSTR("<div class=\"pos-readout\" id=\"pos\">X: %d (%d..%d) &middot; Y: %d (%d..%d)</div></div>"),
           cfg.offsetX, minOffsetX(), maxOffsetX(),
           cfg.offsetY, minOffsetY(), maxOffsetY());
  res.add(buf);

  res.add(PSTR(
    "<div style=\"margin-top:14px\"><a class=\"sec\" href=\"/\">&larr; Back to Settings</a></div>"
    "<script>"
    "var saveBtn=document.getElementById('saveBtn'),revertBtn=document.getElementById('revertBtn');"
    "function setDirty(d){saveBtn.classList.toggle('dirty',d);saveBtn.textContent=d?'Save Position Changes':'Position Saved';revertBtn.classList.toggle('hidden',!d);}"
    "function revertPos(){var t=document.getElementById('toast');t.textContent='Reverting...';"
    "fetch('/panel/revert',{method:'POST'}).then(function(r){return r.text();}).then(function(txt){"
    "document.getElementById('pos').innerHTML=txt;setDirty(false);t.textContent='Position reverted';"
    "setTimeout(function(){t.textContent='';},2500);}).catch(function(){t.textContent='Revert failed';});}"
    "function runTest(m){"
    "var t=document.getElementById('toast');"
    "fetch('/panel/test',{method:'POST',body:new URLSearchParams({mode:m})})"
    ".then(function(r){return r.text();}).then(function(msg){t.textContent=msg;});"
    "}"
    "function nudge(dx,dy,rst){"
    "var p=new URLSearchParams();if(rst){p.set('reset','1');}else{p.set('dx',dx);p.set('dy',dy);}"
    "fetch('/panel/shift',{method:'POST',body:p}).then(function(r){"
    "setDirty(r.headers.get('X-Pos-Dirty')==='1');return r.text();"
    "}).then(function(txt){document.getElementById('pos').innerHTML=txt;});"
    "}"
    "function savePos(){"
    "var t=document.getElementById('toast');t.textContent='Saving...';"
    "fetch('/panel/save',{method:'POST'}).then(function(r){return r.text();}).then(function(msg){"
    "setDirty(false);t.textContent=msg;setTimeout(function(){t.textContent='';},2500);"
    "}).catch(function(){t.textContent='Save failed';});"
    "}"
    "</script></div></body></html>"
  ));
  res.send(200, "text/html");
}

void handlePanelTest() {
  if (!requireAuth()) return;
  rainbowPreviewOverride = false;
  String mode = server.hasArg("mode") ? server.arg("mode") : "off";
  mode.toLowerCase();
  if (mode == "r" || mode == "red") {
    setTestMode(TEST_RED);
    server.send(200, "text/plain", "Testing Red (all pixels)");
  } else if (mode == "g" || mode == "green") {
    setTestMode(TEST_GREEN);
    server.send(200, "text/plain", "Testing Green (all pixels)");
  } else if (mode == "b" || mode == "blue") {
    setTestMode(TEST_BLUE);
    server.send(200, "text/plain", "Testing Blue (all pixels)");
  } else if (mode == "88") {
    setTestMode(TEST_EIGHTS);
    server.send(200, "text/plain", cfg.showSeconds ? "Showing 88:88:88" : "Showing 88:88");
  } else {
    setTestMode(TEST_NONE);
    server.send(200, "text/plain", "Returned to clock");
  }
}

void handlePanelShift() {
  if (!requireAuth()) return;
  if (server.hasArg("reset")) {
    cfg.offsetX = 0;
    cfg.offsetY = 0;
  } else {
    int dx = server.hasArg("dx") ? server.arg("dx").toInt() : 0;
    int dy = server.hasArg("dy") ? server.arg("dy").toInt() : 0;
    cfg.offsetX = constrain((int)cfg.offsetX + dx, minOffsetX(), maxOffsetX());
    cfg.offsetY = constrain((int)cfg.offsetY + dy, minOffsetY(), maxOffsetY());
  }

  if (notifyActive) notifyActive = false;
  displaySleeping = false;
  if (testMode == TEST_EIGHTS) {
    testStartMs = millis();
    drawAllEights();
  } else {
    testMode = TEST_NONE;
    forceTimeRedraw();
  }
  resumeDisplay();

  char buf[96];
  snprintf_P(buf, sizeof(buf), PSTR("X: %d (%d..%d) &middot; Y: %d (%d..%d)"),
           cfg.offsetX, minOffsetX(), maxOffsetX(),
           cfg.offsetY, minOffsetY(), maxOffsetY());
  bool posDirty = (cfg.offsetX != savedCfg.offsetX || cfg.offsetY != savedCfg.offsetY);
  server.sendHeader("X-Pos-Dirty", posDirty ? "1" : "0");
  server.send(200, "text/html", buf);
}

void handlePanelSave() {
  if (!requireAuth()) return;
  bool wroteFlash = saveConfigIfChanged();
  mqttStateDirty = true;
  server.send(200, "text/plain", wroteFlash ? "Position saved" : "No changes to save");
}

void handlePanelRevert() {
  if (!requireAuth()) return;
  cfg.offsetX = savedCfg.offsetX;
  cfg.offsetY = savedCfg.offsetY;

  if (notifyActive) notifyActive = false;
  displaySleeping = false;
  if (testMode == TEST_EIGHTS) {
    testStartMs = millis();
    drawAllEights();
  } else {
    testMode = TEST_NONE;
    forceTimeRedraw();
  }
  resumeDisplay();

  char buf[96];
  snprintf_P(buf, sizeof(buf), PSTR("X: %d (%d..%d) &middot; Y: %d (%d..%d)"),
           cfg.offsetX, minOffsetX(), maxOffsetX(),
           cfg.offsetY, minOffsetY(), maxOffsetY());
  mqttStateDirty = true;
  server.send(200, "text/html", buf);
}

// --- Hidden /rainbow Calibration Page & API ---
void buildRainbowJson(char* out, size_t outSize, const uint8_t rgb[7][3]) {
  snprintf_P(out, outSize,
             PSTR("[[%u,%u,%u],[%u,%u,%u],[%u,%u,%u],[%u,%u,%u],[%u,%u,%u],[%u,%u,%u],[%u,%u,%u]]"),
             rgb[0][0], rgb[0][1], rgb[0][2],
             rgb[1][0], rgb[1][1], rgb[1][2],
             rgb[2][0], rgb[2][1], rgb[2][2],
             rgb[3][0], rgb[3][1], rgb[3][2],
             rgb[4][0], rgb[4][1], rgb[4][2],
             rgb[5][0], rgb[5][1], rgb[5][2],
             rgb[6][0], rgb[6][1], rgb[6][2]);
}

void applyRainbowLivePreview() {
  rainbowPreviewOverride = true;
  rainbowPreviewStartMs = millis();
  if (notifyActive) {
    notifyActive = false;
    mqttStateDirty = true;
  }
  displaySleeping = false;
  if (testMode == TEST_EIGHTS) {
    testStartMs = millis();
    drawAllEights();
  } else {
    if (testMode != TEST_NONE) testMode = TEST_NONE;
    if (clockInitialized) applyDisplayStyle();
  }
  resumeDisplay();
}

void handleRainbowPage() {
  if (!requireAuth()) return;
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  HttpResponseBuf res(16384);
  appendHtmlHead(res.body, "Rainbow");

  char buf[384];
  char rbJson[140];
  buildRainbowJson(rbJson, sizeof(rbJson), cfg.rainbowRgb);
  bool rbDirty = !cfg.rainbowEquals(savedCfg);

  snprintf_P(buf, sizeof(buf),
             PSTR("<div class=\"hdr\"><h1>Rainbow Calibration</h1><span class=\"ver\">%s</span></div>"
                  "<div class=\"sub\">4-bit BCM (0&ndash;15) per digit &amp; colons. Large HH:MM uses H1, H2, M2, S2.</div>"),
             FW_VERSION);
  res.add(buf);

  snprintf_P(buf, sizeof(buf),
             PSTR("<div class=\"savebar\"><div class=\"savebar-row\">"
                  "<button id=\"saveBtn\" type=\"button\" class=\"savebtn%s\" onclick=\"saveRb()\">%s</button>"
                  "<button id=\"revertBtn\" type=\"button\" class=\"revertbtn%s\" onclick=\"revertRb()\">Revert</button>"
                  "</div><div id=\"toast\"></div></div>"),
             rbDirty ? " dirty" : "",
             rbDirty ? "Save Palette Changes" : "Palette Saved",
             rbDirty ? "" : " hidden");
  res.add(buf);

  res.add(PSTR(
    "<div class=\"card\"><h2>Digits &amp; Colons (Live Preview)</h2>"
    "<div class=\"hint\" style=\"margin:0 0 10px\">Adjusting any slider previews Rainbow immediately on the panel (even if solid color is selected).</div>"
    "<div id=\"rbList\"></div>"
    "<div class=\"actions\" style=\"margin-top:12px\">"
    "<button id=\"eightsBtn\" type=\"button\" class=\"sec\" onclick=\"toggle88()\">Show 88:88:88</button>"
    "<button type=\"button\" class=\"sec\" onclick=\"resetDef()\">Reset Defaults</button>"
    "</div></div>"
    "<div class=\"card\"><div class=\"card-hdr\"><h2>Palette Summary</h2>"
    "<button type=\"button\" class=\"icon-btn\" onclick=\"copySum()\">Copy</button></div>"
    "<textarea id=\"rbSum\" class=\"rb-sum\" readonly></textarea></div>"
    "<div style=\"margin-top:14px\"><a class=\"sec\" href=\"/\">&larr; Back to Settings</a></div>"
  ));

  snprintf_P(buf, sizeof(buf), PSTR("<script>var rb=%s,eights=%s,eLbl='%s';"),
             rbJson, (testMode == TEST_EIGHTS) ? "true" : "false",
             cfg.showSeconds ? "Show 88:88:88" : "Show 88:88");
  res.add(buf);
  res.add(PSTR(
    "var names=['H1 (Hours Tens)','H2 (Hours Units)','M1 (Min Tens)','M2 (Min Units)','S1 (Sec Tens)','S2 (Sec Units)','Colons'];"
    "var tags=['H1','H2','M1','M2','S1','S2','CL'];"
    "var chLbl=['R','G','B'],chCls=['cr','cg','cb'];"
    "var saveBtn=document.getElementById('saveBtn'),revertBtn=document.getElementById('revertBtn'),toast=document.getElementById('toast'),pvTmr=null,toastTmr=null;"
    "function showToast(m){toast.textContent=m;clearTimeout(toastTmr);toastTmr=setTimeout(function(){toast.textContent='';},2500);}"
    "function setDirty(d){saveBtn.classList.toggle('dirty',d);saveBtn.textContent=d?'Save Palette Changes':'Palette Saved';revertBtn.classList.toggle('hidden',!d);}"
    "function h2(n){var s=(n*17).toString(16).toUpperCase();return s.length<2?'0'+s:s;}"
    "function hexOf(c){return '#'+h2(c[0])+h2(c[1])+h2(c[2]);}"
    "function pad2(n){return n<10?' '+n:''+n;}"
    "function renderSummary(){"
    "var out=[];for(var i=0;i<7;i++){var c=rb[i];out.push(tags[i]+': ('+pad2(c[0])+','+pad2(c[1])+','+pad2(c[2])+') '+hexOf(c));}"
    "document.getElementById('rbSum').value=out.join('\\n');}"
    "function updateSlotUI(i){"
    "var c=rb[i],hx=hexOf(c);"
    "document.getElementById('dot'+i).style.background=hx;"
    "document.getElementById('hx'+i).textContent=hx+' ('+c[0]+','+c[1]+','+c[2]+')';"
    "for(var k=0;k<3;k++){document.getElementById('sl'+i+'_'+k).value=c[k];document.getElementById('vl'+i+'_'+k).textContent=c[k];}"
    "renderSummary();}"
    "function sendSlot(i){clearTimeout(pvTmr);pvTmr=setTimeout(function(){"
    "var c=rb[i],p=new URLSearchParams({slot:i,r:c[0],g:c[1],b:c[2]});"
    "fetch('/rainbow/preview',{method:'POST',body:p}).then(function(r){setDirty(r.headers.get('X-Rb-Dirty')==='1');}).catch(function(){});"
    "},40);}"
    "function setCh(i,k,v){v=Math.max(0,Math.min(15,parseInt(v,10)||0));rb[i][k]=v;updateSlotUI(i);sendSlot(i);}"
    "function bump(i,k,d){setCh(i,k,rb[i][k]+d);}"
    "function buildUI(){"
    "var h='';for(var i=0;i<7;i++){"
    "h+='<div class=\"rb-slot\"><div class=\"rb-hdr\"><span class=\"rb-lbl\"><span id=\"dot'+i+'\" class=\"rb-dot\"></span>'+names[i]+'</span><span id=\"hx'+i+'\" class=\"rb-hex\"></span></div>';"
    "for(var k=0;k<3;k++){"
    "h+='<div class=\"rb-ch\"><span class=\"'+chCls[k]+'\">'+chLbl[k]+'</span>'"
    "+'<button type=\"button\" onclick=\"bump('+i+','+k+',-1)\">&minus;</button>'"
    "+'<input id=\"sl'+i+'_'+k+'\" type=\"range\" min=\"0\" max=\"15\" step=\"1\" oninput=\"setCh('+i+','+k+',this.value)\">'"
    "+'<button type=\"button\" onclick=\"bump('+i+','+k+',1)\">+</button>'"
    "+'<span id=\"vl'+i+'_'+k+'\"></span></div>';}"
    "h+='</div>';}"
    "document.getElementById('rbList').innerHTML=h;"
    "for(var i=0;i<7;i++)updateSlotUI(i);"
    "document.getElementById('eightsBtn').textContent=eights?'Show Clock':eLbl;}"
    "function saveRb(){showToast('Saving...');fetch('/rainbow/save',{method:'POST'}).then(function(r){return r.text();}).then(function(m){setDirty(false);showToast(m);}).catch(function(){showToast('Save failed');});}"
    "function revertRb(){showToast('Reverting...');fetch('/rainbow/revert',{method:'POST'}).then(function(r){return r.json();}).then(function(arr){rb=arr;for(var i=0;i<7;i++)updateSlotUI(i);setDirty(false);showToast('Palette reverted');}).catch(function(){showToast('Revert failed');});}"
    "function resetDef(){showToast('Applying defaults...');fetch('/rainbow/defaults',{method:'POST'}).then(function(r){setDirty(r.headers.get('X-Rb-Dirty')==='1');return r.json();}).then(function(arr){rb=arr;for(var i=0;i<7;i++)updateSlotUI(i);showToast('Defaults loaded (unsaved)');}).catch(function(){showToast('Reset failed');});}"
    "function toggle88(){eights=!eights;document.getElementById('eightsBtn').textContent=eights?'Show Clock':eLbl;"
    "fetch('/rainbow/preview',{method:'POST',body:new URLSearchParams({eights:eights?'1':'0'})}).catch(function(){});}"
    "function copySum(){var el=document.getElementById('rbSum');"
    "if(navigator.clipboard&&navigator.clipboard.writeText){navigator.clipboard.writeText(el.value).then(function(){showToast('Summary copied');}).catch(function(){el.select();document.execCommand('copy');showToast('Summary copied');});}"
    "else{el.select();document.execCommand('copy');showToast('Summary copied');}}"
    "buildUI();"
    "</script></div></body></html>"
  ));
  res.send(200, "text/html");
}

void handleRainbowPreview() {
  if (!requireAuth()) return;

  if (server.hasArg("eights")) {
    bool want88 = parseHttpBool("eights", false);
    if (want88) {
      testMode = TEST_EIGHTS;
      testStartMs = millis();
    } else if (testMode == TEST_EIGHTS) {
      testMode = TEST_NONE;
      forceTimeRedraw();
    }
  }

  if (server.hasArg("slot")) {
    int slot = server.arg("slot").toInt();
    if (slot >= 0 && slot < 7) {
      if (server.hasArg("r")) cfg.rainbowRgb[slot][0] = (uint8_t)constrain(server.arg("r").toInt(), 0L, 15L);
      if (server.hasArg("g")) cfg.rainbowRgb[slot][1] = (uint8_t)constrain(server.arg("g").toInt(), 0L, 15L);
      if (server.hasArg("b")) cfg.rainbowRgb[slot][2] = (uint8_t)constrain(server.arg("b").toInt(), 0L, 15L);
    }
  }

  applyRainbowLivePreview();

  server.sendHeader("X-Rb-Dirty", cfg.rainbowEquals(savedCfg) ? "0" : "1");
  server.send(200, "text/plain", "OK");
}

void handleRainbowSave() {
  if (!requireAuth()) return;
  bool wroteFlash = saveConfigIfChanged();
  mqttStateDirty = true;
  server.send(200, "text/plain", wroteFlash ? "Rainbow palette saved" : "No changes to save");
}

void handleRainbowRevert() {
  if (!requireAuth()) return;
  memcpy(cfg.rainbowRgb, savedCfg.rainbowRgb, sizeof(cfg.rainbowRgb));
  applyRainbowLivePreview();
  char rbJson[140];
  buildRainbowJson(rbJson, sizeof(rbJson), cfg.rainbowRgb);
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  server.send(200, "application/json", rbJson);
}

void handleRainbowDefaults() {
  if (!requireAuth()) return;
  memcpy(cfg.rainbowRgb, DEFAULT_RAINBOW_RGB, sizeof(cfg.rainbowRgb));
  applyRainbowLivePreview();
  char rbJson[140];
  buildRainbowJson(rbJson, sizeof(rbJson), cfg.rainbowRgb);
  server.sendHeader("X-Rb-Dirty", cfg.rainbowEquals(savedCfg) ? "0" : "1");
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  server.send(200, "application/json", rbJson);
}

// --- Web UI Access Control Handlers ---
void handleAuthUpdate() {
  if (!requireAuth()) return;

  if (parseHttpBool("clear", false)) {
    cfg.webPass[0] = '\0';
    savedCfg.webPass[0] = '\0';
    writeConfigFile(true);
    server.send(200, "text/plain", "Password removed");
    return;
  }

  String rawPass = server.hasArg("pass") ? server.arg("pass") : "";
  if (rawPass.length() == 0) {
    server.send(400, "text/plain", "Password cannot be empty");
    return;
  }
  if (rawPass.length() > 32) {
    server.send(400, "text/plain", "Max 32 characters");
    return;
  }
  char cleanPass[33];
  for (size_t i = 0; i < rawPass.length(); i++) {
    unsigned char c = (unsigned char)rawPass[i];
    if (c < 32 || c > 126) {
      server.send(400, "text/plain", "Use printable ASCII characters only");
      return;
    }
    cleanPass[i] = (char)c;
  }
  cleanPass[rawPass.length()] = '\0';

  strcpy(cfg.webPass, cleanPass);
  strcpy(savedCfg.webPass, cleanPass);
  writeConfigFile(true);
  bootGraceExpired = true; // Lock immediately so credentials can be verified right away
  server.send(200, "text/plain", "Password saved — Web UI locked");
}

void handleAuthLock() {
  if (!requireAuth()) return;
  bootGraceExpired = true;
  server.send(200, "text/plain", "Web UI locked");
}

void applyVisualArgsFromRequest(bool& formatChanged) {
  formatChanged = false;

  if (server.hasArg("name")) {
    sanitizeDeviceName(cfg.deviceName, sizeof(cfg.deviceName), server.arg("name").c_str());
  }

  if (server.hasArg("tz")) {
    String tzArg = server.arg("tz");
    tzArg.trim();
    if (tzArg.length() > 0 && tzArg != cfg.tz) {
      strncpy(cfg.tz, tzArg.c_str(), sizeof(cfg.tz) - 1);
      cfg.tz[sizeof(cfg.tz) - 1] = '\0';
      setenv("TZ", cfg.tz, 1);
      tzset();
      formatChanged = true;
    }
  }

  bool newH24 = server.hasArg("h24");
  if (newH24 != cfg.hour24) {
    cfg.hour24 = newH24;
    formatChanged = true;
  }

  bool newLead0 = server.hasArg("lead0");
  if (newLead0 != cfg.leadingZero) {
    cfg.leadingZero = newLead0;
    formatChanged = true;
  }

  bool newSec = server.hasArg("sec");
  if (newSec != cfg.showSeconds) {
    cfg.showSeconds = newSec;
    clampOffsets();
    formatChanged = true;
  }

  cfg.blinkColon = server.hasArg("blink");

  if (server.hasArg("color")) {
    String c = server.arg("color");
    c.trim();
    c.toUpperCase();
    if (isValidHexColor(c)) {
      strncpy(cfg.colorHex, c.c_str(), sizeof(cfg.colorHex) - 1);
      cfg.colorHex[sizeof(cfg.colorHex) - 1] = '\0';
    }
  }

  if (server.hasArg("rainbow")) {
    cfg.rainbowMode = (server.arg("rainbow") == "1");
  }

  cfg.boldFont = server.hasArg("bold");

  if (server.hasArg("mstyle")) {
    cfg.morphStyle = constrain(server.arg("mstyle").toInt(), 0, (int)MORPH_NONE);
  }

  if (server.hasArg("morph")) {
    cfg.morphDelay = constrain(server.arg("morph").toInt(), 5, 250);
  }

  cfg.nightEnabled = server.hasArg("nm_en");
  if (server.hasArg("nm_start")) cfg.nightStart = constrain(server.arg("nm_start").toInt(), 0, 23);
  if (server.hasArg("nm_end"))   cfg.nightEnd   = constrain(server.arg("nm_end").toInt(), 0, 23);
  if (server.hasArg("nm_act"))   cfg.nightAction = (server.arg("nm_act") == "1") ? NIGHT_COLOR : NIGHT_OFF;

  if (server.hasArg("nm_col")) {
    String nc = server.arg("nm_col");
    nc.trim();
    nc.toUpperCase();
    if (isValidHexColor(nc)) {
      strncpy(cfg.nightColorHex, nc.c_str(), sizeof(cfg.nightColorHex) - 1);
      cfg.nightColorHex[sizeof(cfg.nightColorHex) - 1] = '\0';
    }
  }
}

void triggerDemoMorph() {
  DisplayLock lock;
  if (!clockInitialized || displaySleeping || testMode != TEST_NONE || notifyActive) return;
  int firstDigit = cfg.showSeconds ? 0 : 2;
  for (int i = firstDigit; i < NUM_DIGITS; i++) {
    digits[i]->TriggerPreviewMorph();
  }
}

void handlePreview() {
  if (!requireAuth()) return;
  rainbowPreviewOverride = false;
  bool formatChanged = false;
  applyVisualArgsFromRequest(formatChanged);

  bool wasNotify = notifyActive;
  if (notifyActive) {
    notifyActive = false;
    mqttStateDirty = true;
  }
  if (testMode != TEST_NONE) {
    testMode = TEST_NONE;
  }

  if (clockInitialized) {
    updateNightState(getCurrentHour24());
    if (!displaySleeping) {
      if (formatChanged || wasNotify) {
        forceTimeRedraw();
      } else {
        applyDisplayStyle();
      }
      if (server.hasArg("demo")) {
        triggerDemoMorph();
      }
    }
  }

  server.send(200, "text/plain", "OK");
}

void handleSave() {
  if (!requireAuth()) return;
  rainbowPreviewOverride = false;
  bool tzOrFormatChanged = false;
  bool ntpChanged = false;
  Config prevMqtt = cfg;

  if (server.hasArg("ntp")) {
    String ntpArg = server.arg("ntp");
    ntpArg.trim();
    if (ntpArg != cfg.ntpServer) {
      strncpy(cfg.ntpServer, ntpArg.c_str(), sizeof(cfg.ntpServer) - 1);
      cfg.ntpServer[sizeof(cfg.ntpServer) - 1] = '\0';
      ntpChanged = true;
    }
  }

  cfg.mqttEnabled = server.hasArg("mqtt_en");
  if (server.hasArg("mqtt_host")) {
    String mh = server.arg("mqtt_host");
    mh.trim();
    strncpy(cfg.mqttBroker, mh.c_str(), sizeof(cfg.mqttBroker) - 1);
    cfg.mqttBroker[sizeof(cfg.mqttBroker) - 1] = '\0';
  }
  if (server.hasArg("mqtt_port")) {
    int mp = server.arg("mqtt_port").toInt();
    cfg.mqttPort = (mp >= 1 && mp <= 65535) ? (uint16_t)mp : 1883;
  }
  if (server.hasArg("mqtt_user")) {
    String mu = server.arg("mqtt_user");
    mu.trim();
    strncpy(cfg.mqttUser, mu.c_str(), sizeof(cfg.mqttUser) - 1);
    cfg.mqttUser[sizeof(cfg.mqttUser) - 1] = '\0';
  }
  if (server.hasArg("mqtt_pass")) {
    String mpw = server.arg("mqtt_pass");
    strncpy(cfg.mqttPass, mpw.c_str(), sizeof(cfg.mqttPass) - 1);
    cfg.mqttPass[sizeof(cfg.mqttPass) - 1] = '\0';
  }
  if (server.hasArg("mqtt_topic")) {
    sanitizePrefix(cfg.mqttPrefix, sizeof(cfg.mqttPrefix), server.arg("mqtt_topic").c_str());
  }

  bool formatChanged = false;
  applyVisualArgsFromRequest(formatChanged);
  if (formatChanged) tzOrFormatChanged = true;

  if (ntpChanged) {
    configureNtp();
  }

  syncHostnameAndMdns();

  bool mqttChanged = !cfg.mqttEquals(prevMqtt);
  bool wroteFlash = saveConfigIfChanged();

  bool wasNotify = notifyActive;
  if (notifyActive) {
    notifyActive = false;
  }
  if (clockInitialized && testMode == TEST_NONE) {
    updateNightState(getCurrentHour24());
    if (!displaySleeping) {
      if (tzOrFormatChanged || wasNotify) {
        forceTimeRedraw();
      } else {
        applyDisplayStyle();
      }
    }
  }

  if (mqttChanged) {
    mqttReconnectNow();
  } else {
    mqttStateDirty = true;
  }

  server.send(200, "text/plain", wroteFlash ? "Settings saved" : "No changes to save");
}

void handleRevert() {
  if (!requireAuth()) return;
  rainbowPreviewOverride = false;
  bool tzChanged = (strcmp(cfg.tz, savedCfg.tz) != 0);
  bool ntpChanged = (strcmp(cfg.ntpServer, savedCfg.ntpServer) != 0);
  bool mqttChanged = !cfg.mqttEquals(savedCfg);
  bool layoutChanged = (cfg.hour24 != savedCfg.hour24 ||
                        cfg.leadingZero != savedCfg.leadingZero ||
                        cfg.showSeconds != savedCfg.showSeconds ||
                        cfg.offsetX != savedCfg.offsetX ||
                        cfg.offsetY != savedCfg.offsetY ||
                        tzChanged);

  cfg = savedCfg;

  if (tzChanged) {
    setenv("TZ", cfg.tz, 1);
    tzset();
  }
  if (ntpChanged) {
    configureNtp();
  }

  bool wasNotify = notifyActive;
  if (notifyActive) {
    notifyActive = false;
  }
  if (testMode != TEST_NONE) {
    testMode = TEST_NONE;
  }

  if (clockInitialized) {
    updateNightState(getCurrentHour24());
    if (!displaySleeping) {
      if (layoutChanged || wasNotify) {
        forceTimeRedraw();
      } else {
        applyDisplayStyle();
      }
    }
  }

  if (mqttChanged) {
    mqttReconnectNow();
  } else {
    mqttStateDirty = true;
  }

  server.send(200, "text/plain", "Reverted");
}

void handleSetTime() {
  if (!requireAuth()) return;
  bool updated = false;

  if (server.hasArg("epoch")) {
    unsigned long ep = strtoul(server.arg("epoch").c_str(), nullptr, 10);
    if (ep > 1700000000UL) {
      setSystemEpoch((time_t)ep);
      updated = true;
    }
  } else if (server.hasArg("hms")) {
    String hms = server.arg("hms");
    hms.trim();
    int hh = 0, mm = 0, ss = 0;
    int parsed = sscanf(hms.c_str(), "%d:%d:%d", &hh, &mm, &ss);
    if (parsed >= 2) {
      hh = constrain(hh, 0, 23);
      mm = constrain(mm, 0, 59);
      ss = constrain(ss, 0, 59);

      setenv("TZ", cfg.tz, 1);
      tzset();
      time_t cur = time(nullptr);
      struct tm t;
      if (cur > 1700000000) {
        localtime_r(&cur, &t);
      } else {
        memset(&t, 0, sizeof(t));
        t.tm_year = 2026 - 1900;
        t.tm_mon  = 0;
        t.tm_mday = 1;
      }
      t.tm_hour = hh;
      t.tm_min  = mm;
      t.tm_sec  = ss;
      t.tm_isdst = -1;
      time_t newEp = mktime(&t);
      if (newEp > 1700000000) {
        setSystemEpoch(newEp);
        updated = true;
      }
    }
  }

  if (!updated) {
    server.send(400, "text/plain", "Invalid time");
    return;
  }

  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);

  lastRenderedEpoch = now;
  secondTickMs = millis();

  if (notifyActive) {
    notifyActive = false;
  }
  if (testMode != TEST_NONE) {
    testMode = TEST_NONE;
  }
  clockInitialized = true;
  updateNightState(t.tm_hour);
  if (!displaySleeping) {
    forceTimeRedraw();
    resumeDisplay();
  }

  char msg[32];
  snprintf_P(msg, sizeof(msg), PSTR("Time set to %02d:%02d:%02d"), t.tm_hour, t.tm_min, t.tm_sec);
  server.send(200, "text/plain", msg);
}

// --- Wi-Fi Disconnect Diagnostics & Reconnect Watchdog ---
static portMUX_TYPE wifiStatsMux = portMUX_INITIALIZER_UNLOCKED;
static const char* const MONTH_ABBR[12] = {
  "Jan", "Feb", "Mar", "Apr", "May", "Jun",
  "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};

void formatBuildDateTime(char* dst, size_t dstSize) {
  const char* d = __DATE__; // "Mmm dd yyyy"
  int day = (d[4] == ' ') ? (d[5] - '0') : ((d[4] - '0') * 10 + (d[5] - '0'));
  snprintf_P(dst, dstSize, PSTR("%02d %.3s %.4s %s"), day, d, d + 7, __TIME__);
}

static volatile uint32_t wifiDiscCount = 0;
static volatile uint8_t  wifiLastDiscReason = 0;
static volatile uint32_t wifiLastDiscUptimeSec = 0;
static volatile time_t   wifiLastDiscEpoch = 0;

static const unsigned long WIFI_WD_INTERVAL_MS = 30000UL;  // Retry WiFi.reconnect() every 30s
static const unsigned long WIFI_WD_ESCALATE_MS = 300000UL; // Escalate to disconnect(false)+begin() after 5 min
static unsigned long wifiDownSinceMs = 0;
static unsigned long wifiLastRetryMs = 0;

const char* wifiDiscReasonStr(uint8_t reason) {
  switch (reason) {
    case 0:   return "None";
    case 1:   return "Unspecified";
    case 2:   return "Auth Expire";
    case 3:   return "Auth Leave";
    case 4:   return "Assoc Expire";
    case 5:   return "Assoc Too Many";
    case 6:   return "Not Authed";
    case 7:   return "Not Assoced";
    case 8:   return "Assoc Leave";
    case 9:   return "Assoc Not Authed";
    case 15:  return "4-Way Timeout";
    case 16:  return "Group Key Timeout";
    case 23:  return "802.1X Auth Failed";
    case 200: return "Beacon Timeout";
    case 201: return "No AP Found";
    case 202: return "Auth Fail";
    case 203: return "Assoc Fail";
    case 204: return "Handshake Timeout";
    case 205: return "Connection Fail";
    case 206: return "AP TSF Reset";
    case 207: return "Roaming";
    default:  return "Other";
  }
}

void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    uint32_t up = getUptimeSec();
    time_t now = time(nullptr);
    portENTER_CRITICAL(&wifiStatsMux);
    wifiDiscCount++;
    wifiLastDiscReason = info.wifi_sta_disconnected.reason;
    wifiLastDiscUptimeSec = up;
    wifiLastDiscEpoch = (now > 1700000000) ? now : 0;
    portEXIT_CRITICAL(&wifiStatsMux);
  }
}

void wifiWatchdogLoop() {
  if (WiFi.status() == WL_CONNECTED) {
    wifiDownSinceMs = 0;
    return;
  }
  unsigned long nowMs = millis();
  if (wifiDownSinceMs == 0) {
    wifiDownSinceMs = nowMs;
    wifiLastRetryMs = nowMs;
    return;
  }
  if (nowMs - wifiLastRetryMs < WIFI_WD_INTERVAL_MS) {
    return;
  }
  wifiLastRetryMs = nowMs;
  if (nowMs - wifiDownSinceMs >= WIFI_WD_ESCALATE_MS) {
    // Full STA re-init without rebooting so the clock display stays on during long outages
    WiFi.disconnect(false);
    WiFi.setHostname(mdnsHost);
    WiFi.begin();
    wifiDownSinceMs = nowMs;
  } else {
    WiFi.reconnect();
  }
}

const char* wifiPhyModeStr() {
  uint8_t proto = 0;
  if (esp_wifi_get_protocol(WIFI_IF_STA, &proto) == ESP_OK) {
    if (proto & WIFI_PROTOCOL_11N) return "802.11b/g/n";
    if (proto & WIFI_PROTOCOL_11G) return "802.11b/g";
    if (proto & WIFI_PROTOCOL_11B) return "802.11b";
  }
  return "2.4 GHz";
}

const char* espResetReasonStr() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "Power On";
    case ESP_RST_EXT:       return "External Pin";
    case ESP_RST_SW:        return "Software Restart";
    case ESP_RST_PANIC:     return "Exception / Panic";
    case ESP_RST_INT_WDT:   return "Interrupt WDT";
    case ESP_RST_TASK_WDT:  return "Task WDT";
    case ESP_RST_WDT:       return "Watchdog";
    case ESP_RST_DEEPSLEEP: return "Deep Sleep Wake";
    case ESP_RST_BROWNOUT:  return "Brownout";
    case ESP_RST_SDIO:      return "SDIO Reset";
    default:                return "Unknown";
  }
}

void handleFavicon() {
  disableNagle();
  server.sendHeader("Cache-Control", "public, max-age=86400");
  server.send(204, "image/x-icon", "");
}

void handleStatus() {
  if (!requireAuth()) return;
  const char* mqttState = "disabled";
  if (cfg.mqttEnabled && cfg.mqttBroker[0] != '\0') {
    mqttState = mqttClient.connected() ? "connected" : "disconnected";
  }

  time_t now = time(nullptr);
  char hms[10] = "--:--:--";
  char dateStr[16] = "";
  if (now > 1700000000) {
    struct tm t;
    localtime_r(&now, &t);
    snprintf_P(hms, sizeof(hms), PSTR("%02d:%02d:%02d"), t.tm_hour, t.tm_min, t.tm_sec);
    snprintf_P(dateStr, sizeof(dateStr), PSTR("%02d %s %04d"), t.tm_mday, MONTH_ABBR[t.tm_mon % 12], t.tm_year + 1900);
  }

  uint32_t upSec = getUptimeSec();
  uint32_t syncCountSnap = 0;
  uint32_t syncUpSnap = 0;
  time_t syncEpochSnap = 0;
  portENTER_CRITICAL(&ntpStatsMux);
  syncCountSnap = ntpSyncCount;
  syncUpSnap = lastNtpSyncUptimeSec;
  syncEpochSnap = lastNtpSyncEpoch;
  portEXIT_CRITICAL(&ntpStatsMux);

  long ntpAgeSec = -1;
  char ntpLastStr[24] = "";
  if (syncCountSnap > 0) {
    ntpAgeSec = (upSec >= syncUpSnap) ? (long)(upSec - syncUpSnap) : 0;
    if (syncEpochSnap > 1700000000) {
      struct tm lt;
      localtime_r(&syncEpochSnap, &lt);
      snprintf_P(ntpLastStr, sizeof(ntpLastStr), PSTR("%04d-%02d-%02d %02d:%02d:%02d"),
                 lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec);
    }
  }

  const char* dispState = "Clock";
  if (notifyActive) {
    dispState = "Notification";
  } else if (testMode != TEST_NONE) {
    dispState = "Panel Test";
  } else if (manualSleep) {
    dispState = "Manual Sleep";
  } else if (displaySleeping) {
    dispState = "Night Off";
  } else if (isNightColorActive()) {
    dispState = "Night Color";
  }

  char authState[24] = "Off";
  if (isWebAuthEnabled()) {
    if (isBootGraceActive()) {
      snprintf_P(authState, sizeof(authState), PSTR("Unlocked (%um)"), (unsigned)bootGraceMinutesLeft());
    } else {
      strcpy(authState, "Active");
    }
  }

  uint32_t freeOta = ESP.getFreeSketchSpace();
  char buf[384];
  char esc1[72], esc2[72], esc3[72];

  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  HttpResponseBuf res(1536);

  // Chunk 1: Core status (backward-compatible fields first)
  String ipStr = WiFi.localIP().toString();
  snprintf_P(buf, sizeof(buf),
             PSTR("{\"mqtt\":\"%s\",\"time\":\"%s\",\"date\":\"%s\",\"ntp\":%s,"
                  "\"ip\":\"%s\",\"host\":\"%s\",\"manualSleep\":%s,\"sleeping\":%s,"),
             mqttState, hms, dateStr, ntpSynced ? "true" : "false",
             ipStr.c_str(), mdnsHost,
             manualSleep ? "true" : "false", displaySleeping ? "true" : "false");
  res.add(buf);

  // Chunk 2: Wi-Fi & DHCP network details
  String ssidStr = WiFi.SSID();
  jsonEscape(ssidStr.c_str(), esc1, sizeof(esc1));
  String bssidStr = WiFi.BSSIDstr();
  String macStr = WiFi.macAddress();
  snprintf_P(buf, sizeof(buf),
             PSTR("\"ssid\":\"%s\",\"bssid\":\"%s\",\"channel\":%d,\"rssi\":%d,"
                  "\"phy\":\"%s\",\"mac\":\"%s\","),
             esc1, bssidStr.c_str(), (int)WiFi.channel(), (int)WiFi.RSSI(),
             wifiPhyModeStr(), macStr.c_str());
  res.add(buf);

  String maskStr = WiFi.subnetMask().toString();
  String gwStr = WiFi.gatewayIP().toString();
  String dns1Str = WiFi.dnsIP(0).toString();
  String dns2Str = WiFi.dnsIP(1).toString();
  uint32_t wDiscCntSnap = 0;
  uint8_t  wDiscReasonSnap = 0;
  uint32_t wDiscUpSnap = 0;
  time_t   wDiscEpochSnap = 0;
  portENTER_CRITICAL(&wifiStatsMux);
  wDiscCntSnap = wifiDiscCount;
  wDiscReasonSnap = wifiLastDiscReason;
  wDiscUpSnap = wifiLastDiscUptimeSec;
  wDiscEpochSnap = wifiLastDiscEpoch;
  portEXIT_CRITICAL(&wifiStatsMux);
  long wDiscAgeSec = (wDiscCntSnap > 0) ? ((upSec >= wDiscUpSnap) ? (long)(upSec - wDiscUpSnap) : 0) : -1;
  char wDiscTimeStr[24] = "";
  if (wDiscCntSnap > 0) {
    if (wDiscEpochSnap > 1700000000) {
      struct tm dt;
      localtime_r(&wDiscEpochSnap, &dt);
      snprintf_P(wDiscTimeStr, sizeof(wDiscTimeStr), PSTR("%02d %s %02d:%02d"),
                 dt.tm_mday, MONTH_ABBR[dt.tm_mon % 12], dt.tm_hour, dt.tm_min);
    } else {
      snprintf_P(wDiscTimeStr, sizeof(wDiscTimeStr), PSTR("boot +%lus"), (unsigned long)wDiscUpSnap);
    }
  }
  snprintf_P(buf, sizeof(buf),
             PSTR("\"mask\":\"%s\",\"gw\":\"%s\",\"dns1\":\"%s\",\"dns2\":\"%s\","
                  "\"wifiDiscCount\":%lu,\"wifiDiscReason\":%u,\"wifiDiscText\":\"%s\",\"wifiDiscAgeSec\":%ld,\"wifiDiscTime\":\"%s\","),
             maskStr.c_str(), gwStr.c_str(), dns1Str.c_str(), dns2Str.c_str(),
             (unsigned long)wDiscCntSnap, (unsigned)wDiscReasonSnap, wifiDiscReasonStr(wDiscReasonSnap), wDiscAgeSec, wDiscTimeStr);
  res.add(buf);

  // Chunk 3: Time & NTP details
  jsonEscape(cfg.tz, esc1, sizeof(esc1));
  jsonEscape(cfg.ntpServer, esc2, sizeof(esc2));
  jsonEscape(dhcpNtpServer, esc3, sizeof(esc3));
  snprintf_P(buf, sizeof(buf),
             PSTR("\"tz\":\"%s\",\"ntpCfg\":\"%s\",\"dhcpNtp\":\"%s\","),
             esc1, esc2, esc3);
  res.add(buf);

  jsonEscape(activeNtpPrimary, esc1, sizeof(esc1));
  jsonEscape(activeNtpFallback, esc2, sizeof(esc2));
  snprintf_P(buf, sizeof(buf),
             PSTR("\"ntpPrimary\":\"%s\",\"ntpFallback\":\"%s\",\"ntpCount\":%lu,"
                  "\"ntpLastTime\":\"%s\",\"ntpAgeSec\":%ld,"),
             esc1, esc2, (unsigned long)syncCountSnap, ntpLastStr, ntpAgeSec);
  res.add(buf);

  // Chunk 4: System & Memory
  uint32_t freeHeap = ESP.getFreeHeap();
  uint32_t maxBlock = ESP.getMaxAllocHeap();
  uint8_t heapFrag = (freeHeap > 0 && maxBlock <= freeHeap)
                       ? (uint8_t)(100UL - ((uint64_t)maxBlock * 100ULL) / freeHeap)
                       : 0;
  char buildStr[24];
  formatBuildDateTime(buildStr, sizeof(buildStr));
  snprintf_P(buf, sizeof(buf),
             PSTR("\"fw\":\"%s\",\"build\":\"%s\",\"cpuType\":\"%s\",\"cpuMhz\":%u,\"uptimeSec\":%lu,"
                  "\"resetReason\":\"%s\",\"freeHeap\":%lu,\"heapFrag\":%u,"
                  "\"maxBlock\":%lu,\"freeOta\":%lu,"),
             FW_VERSION, buildStr, ESP.getChipModel(), (unsigned)ESP.getCpuFreqMHz(), (unsigned long)upSec,
             espResetReasonStr(), (unsigned long)freeHeap, (unsigned)heapFrag,
             (unsigned long)maxBlock, (unsigned long)freeOta);
  res.add(buf);

  // Chunk 5: Services & Display
  jsonEscape(cfg.mqttBroker, esc1, sizeof(esc1));
  jsonEscape(cfg.mqttPrefix, esc2, sizeof(esc2));
  snprintf_P(buf, sizeof(buf),
             PSTR("\"mqttBroker\":\"%s\",\"mqttPort\":%u,\"mqttPrefix\":\"%s\",\"mqttClientId\":\"%s\","
                  "\"displayState\":\"%s\",\"showSeconds\":%s,\"rainbow\":%s,"
                  "\"offsetX\":%d,\"offsetY\":%d,\"authState\":\"%s\"}"),
             esc1, (unsigned)cfg.mqttPort, esc2, mqttClientId,
             dispState, cfg.showSeconds ? "true" : "false", cfg.rainbowMode ? "true" : "false",
             (int)cfg.offsetX, (int)cfg.offsetY, authState);
  res.add(buf);
  res.send(200, "application/json");
}

void handleInfoPage() {
  if (!requireAuth()) return;
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  HttpResponseBuf res(18432);
  appendHtmlHead(res.body, "System Info");

  char buf[256];
  snprintf_P(buf, sizeof(buf),
             PSTR("<div class=\"hdr\"><h1>System Info</h1><span class=\"ver\">%s</span></div>"
                  "<div class=\"sub\">Wi-Fi, DHCP, NTP, and runtime diagnostics.</div>"),
             FW_VERSION);
  res.add(buf);

  res.add(PSTR(
    "<div style=\"margin-bottom:14px\">"
    "<button id=\"refBtn\" type=\"button\" class=\"sec\" style=\"font-weight:600\" onclick=\"loadInfo(true)\">Refresh</button>"
    "<div id=\"toast\"></div></div>"

    "<div class=\"card\"><h2>Wi-Fi &amp; Network</h2>"
    "<div class=\"kv\"><span class=\"kv-k\">SSID</span><span class=\"kv-v\" id=\"i_ssid\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">AP BSSID</span><span class=\"kv-v\" id=\"i_bssid\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Channel / PHY</span><span class=\"kv-v\" id=\"i_ch\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Signal (RSSI)</span><span class=\"kv-v\" id=\"i_rssi\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">IP Address</span><span class=\"kv-v\" id=\"i_ip\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Subnet Mask</span><span class=\"kv-v\" id=\"i_mask\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Gateway</span><span class=\"kv-v\" id=\"i_gw\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">DNS Servers</span><span class=\"kv-v\" id=\"i_dns\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">MAC Address</span><span class=\"kv-v\" id=\"i_mac\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">mDNS Host</span><span class=\"kv-v\" id=\"i_host\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Disconnects</span><span class=\"kv-v\" id=\"i_wdisc\" style=\"white-space:pre-line\">-</span></div>"
    "</div>"

    "<div class=\"card\"><h2>Time &amp; NTP</h2>"
    "<div class=\"kv\"><span class=\"kv-k\">Local Time</span><span class=\"kv-v\" id=\"i_time\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Sync Status</span><span class=\"kv-v\" id=\"i_ntpst\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Last NTP Sync</span><span class=\"kv-v\" id=\"i_ntplast\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Sync Count</span><span class=\"kv-v\" id=\"i_ntpcnt\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Active Servers</span><span class=\"kv-v\" id=\"i_ntpsrv\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">DHCP Option 42</span><span class=\"kv-v\" id=\"i_dhcpntp\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Configured NTP</span><span class=\"kv-v\" id=\"i_ntpcfg\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">POSIX TZ</span><span class=\"kv-v\" id=\"i_tz\">-</span></div>"
    "</div>"

    "<div class=\"card\"><h2>System &amp; Memory</h2>"
    "<div class=\"kv\"><span class=\"kv-k\">Firmware</span><span class=\"kv-v\" id=\"i_fw\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">CPU Type</span><span class=\"kv-v\" id=\"i_cputype\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">CPU Clock</span><span class=\"kv-v\" id=\"i_cpu\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Uptime</span><span class=\"kv-v\" id=\"i_up\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Last Reset</span><span class=\"kv-v\" id=\"i_rst\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Free Heap</span><span class=\"kv-v\" id=\"i_heap\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Fragmentation / Max</span><span class=\"kv-v\" id=\"i_frag\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Free OTA Space</span><span class=\"kv-v\" id=\"i_ota\">-</span></div>"
    "</div>"

    "<div class=\"card\"><h2>Services &amp; Display</h2>"
    "<div class=\"kv\"><span class=\"kv-k\">MQTT Status</span><span class=\"kv-v\" id=\"i_mqtt\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">MQTT Broker</span><span class=\"kv-v\" id=\"i_mbroker\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">MQTT Topic / ID</span><span class=\"kv-v\" id=\"i_mtop\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Display State</span><span class=\"kv-v\" id=\"i_disp\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Layout / Color</span><span class=\"kv-v\" id=\"i_lay\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Panel Shift</span><span class=\"kv-v\" id=\"i_shift\">-</span></div>"
    "<div class=\"kv\"><span class=\"kv-k\">Web UI Auth</span><span class=\"kv-v\" id=\"i_auth\">-</span></div>"
    "</div>"

    "<div style=\"margin-top:14px\"><a class=\"sec\" href=\"/\">&larr; Back to Settings</a></div>"
    "<script>"
    "function s(id,v){var e=document.getElementById(id);if(e)e.textContent=v;}"
    "function fmtDur(sec){sec=Math.max(0,Math.floor(sec));var d=Math.floor(sec/86400);sec%=86400;var h=Math.floor(sec/3600);sec%=3600;var m=Math.floor(sec/60);var sc=sec%60;"
    "var p=[];if(d)p.push(d+'d');if(d||h)p.push(h+'h');if(d||h||m)p.push(m+'m');p.push(sc+'s');return p.join(' ');}"
    "function fmtKb(b){return (b/1024).toFixed(1)+' KB';}"
    "function loadInfo(manual){"
    "var btn=document.getElementById('refBtn'),t=document.getElementById('toast');"
    "if(manual&&btn){btn.disabled=true;btn.textContent='Refreshing...';}"
    "fetch('/status?_='+Date.now(),{cache:'no-store'}).then(function(r){return r.json();}).then(function(d){"
    "s('i_ssid',d.ssid||'-');s('i_bssid',d.bssid||'-');"
    "s('i_ch','Ch '+d.channel+' / '+(d.phy||'-'));"
    "var q=d.rssi>=-60?'Excellent':(d.rssi>=-70?'Good':(d.rssi>=-80?'Fair':'Weak'));"
    "s('i_rssi',d.rssi+' dBm ('+q+')');"
    "s('i_ip',d.ip||'-');s('i_mask',d.mask||'-');s('i_gw',d.gw||'-');"
    "var dns=d.dns1||'-';if(d.dns2&&d.dns2!=='0.0.0.0'&&d.dns2!==d.dns1)dns+=', '+d.dns2;s('i_dns',dns);"
    "s('i_mac',d.mac||'-');s('i_host',(d.host||'morphclock')+'.local');"
    "s('i_wdisc',d.wifiDiscCount>0?(d.wifiDiscCount+' - Last: '+(d.wifiDiscTime||'-')+'\\n'+d.wifiDiscReason+' '+d.wifiDiscText):'None');"
    "s('i_time',(d.date?d.date+' ':'')+(d.time||'--:--:--'));"
    "s('i_ntpst',d.ntp?'NTP Synced':'Waiting / Manual');"
    "s('i_ntplast',d.ntpAgeSec>=0?(fmtDur(d.ntpAgeSec)+' ago'+(d.ntpLastTime?' ('+d.ntpLastTime.slice(11)+')':'')):'Never');"
    "s('i_ntpcnt',''+d.ntpCount);"
    "s('i_ntpsrv',(d.ntpPrimary||'-')+(d.ntpFallback?' / '+d.ntpFallback:''));"
    "s('i_dhcpntp',d.dhcpNtp||'None offered');"
    "s('i_ntpcfg',d.ntpCfg||'Auto (DHCP / pool.ntp.org)');"
    "s('i_tz',d.tz||'-');"
    "s('i_fw',(d.fw||'-')+(d.build?' ('+d.build+')':''));"
    "s('i_cputype',d.cpuType||'-');"
    "var cpuEl=document.getElementById('i_cpu');if(cpuEl){cpuEl.textContent=d.cpuMhz+' MHz';cpuEl.style.color=d.cpuMhz>=160?'var(--fg)':'#fbbf24';}"
    "s('i_up',fmtDur(d.uptimeSec||0));s('i_rst',d.resetReason||'-');"
    "s('i_heap',fmtKb(d.freeHeap||0));"
    "s('i_frag',(d.heapFrag||0)+'% / '+fmtKb(d.maxBlock||0));"
    "s('i_ota',fmtKb(d.freeOta||0));"
    "s('i_mqtt',d.mqtt==='connected'?'Connected':(d.mqtt==='disconnected'?'Disconnected':'Disabled'));"
    "s('i_mbroker',d.mqttBroker?(d.mqttBroker+':'+d.mqttPort):'Not configured');"
    "s('i_mtop',(d.mqttPrefix||'-')+' / '+(d.mqttClientId||'-'));"
    "s('i_disp',d.displayState||'-');"
    "s('i_lay',(d.showSeconds?'HH:MM:SS':'Large HH:MM')+' / '+(d.rainbow?'Rainbow':'Solid'));"
    "s('i_shift','X: '+d.offsetX+' , Y: '+d.offsetY);"
    "s('i_auth',d.authState||'Off');"
    "if(manual&&t){t.textContent='Updated '+(d.time||'');setTimeout(function(){t.textContent='';},2500);}"
    "}).catch(function(){if(t)t.textContent='Refresh failed';}).finally(function(){if(btn){btn.disabled=false;btn.textContent='Refresh';}});}"
    "loadInfo(false);"
    "</script></div></body></html>"
  ));
  res.send(200, "text/html");
}

void handleWake() {
  if (!requireAuth()) return;
  manualSleep = false;
  if (notifyActive) notifyActive = false;
  if (testMode != TEST_NONE) testMode = TEST_NONE;
  if (clockInitialized) {
    updateNightState(getCurrentHour24());
    if (!displaySleeping) {
      forceTimeRedraw();
      resumeDisplay();
    }
  }
  mqttStateDirty = true;
  server.send(200, "text/plain",
              displaySleeping ? "Manual sleep cleared (Night Mode active)" : "Display woken");
}

void handleUpdatePage() {
  if (!requireAuth()) return;
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  HttpResponseBuf res(14336);
  appendHtmlHead(res.body, "Update");

  uint32_t maxSketchSpace = ESP.getFreeSketchSpace();
  char buf[384];
  snprintf_P(buf, sizeof(buf),
           PSTR("<div class=\"hdr\"><h1>Firmware Update</h1><span class=\"ver\">%s</span></div>"
           "<div class=\"sub\">Upload a compiled .bin file (Sketch &rarr; Export Compiled Binary).</div>"),
           FW_VERSION);
  res.add(buf);

  res.add(PSTR(
    "<div class=\"card\">"
    "<form id=\"upForm\" method=\"POST\" action=\"/update\" enctype=\"multipart/form-data\">"
    "<label for=\"fw\">Firmware Binary (.bin)</label>"
    "<input id=\"fw\" type=\"file\" name=\"firmware\" accept=\".bin\" required>"
    "<div id=\"fwMsg\" class=\"fw-msg hidden\"></div>"
    "<button id=\"upBtn\" type=\"submit\" class=\"primary\" disabled>Upload Firmware</button>"
    "</form></div>"
    "<div style=\"margin-top:14px\"><a class=\"sec\" href=\"/\">&larr; Back to Settings</a></div>"
  ));

  snprintf_P(buf, sizeof(buf),
           PSTR("<script>var curVer=\"%s\",maxSp=%lu;"),
           FW_VERSION, (unsigned long)maxSketchSpace);
  res.add(buf);

  // Split marker prefix/suffix in JS so the compiled binary only contains
  // one literal copy of the firmware tag (FW_MARKER).
  res.add(PSTR(
    "var fwIn=document.getElementById('fw'),fwMsg=document.getElementById('fwMsg'),upBtn=document.getElementById('upBtn');"
    "var pfx='@@MORPH'+'CLK|ESP32|',sfx='@'+'@',fwOk=false;"
    "function setMsg(cls,txt){fwMsg.className='fw-msg '+cls;fwMsg.textContent=txt;}"
    "function findSeq(b,s,from){var n=s.length,lim=b.length-n,c0=s.charCodeAt(0);"
    "for(var i=from;i<=lim;i++){if(b[i]!==c0)continue;var ok=true;"
    "for(var j=1;j<n;j++){if(b[i+j]!==s.charCodeAt(j)){ok=false;break;}}if(ok)return i;}return -1;}"
    "function cmpVer(a,b){var pa=a.replace(/^v/i,'').split('.').map(Number),pb=b.replace(/^v/i,'').split('.').map(Number);"
    "for(var i=0;i<Math.max(pa.length,pb.length);i++){var da=pa[i]||0,db=pb[i]||0;if(da!==db)return da>db?1:-1;}return 0;}"
    "fwIn.addEventListener('change',function(){"
    "fwOk=false;upBtn.disabled=true;var f=fwIn.files&&fwIn.files[0];"
    "if(!f){fwMsg.className='fw-msg hidden';return;}"
    "if(!f.size||f.size>maxSp){setMsg('err','Invalid file size ('+Math.ceil(f.size/1024)+' KB; max '+Math.floor(maxSp/1024)+' KB).');return;}"
    "setMsg('','Checking firmware file...');"
    "var rd=new FileReader();"
    "rd.onload=function(){"
    "var b=new Uint8Array(rd.result);"
    "if(b[0]!==0xE9){setMsg('err','Invalid firmware file \\u2014 not an ESP32 .bin image.');return;}"
    "var pos=findSeq(b,pfx,0);"
    "if(pos<0){setMsg('err','Invalid firmware file \\u2014 not a Morphing Clock (ESP32) binary.');return;}"
    "var vs=pos+pfx.length,ve=findSeq(b,sfx,vs);"
    "if(ve<0||ve-vs>20){setMsg('err','Corrupt firmware version tag.');return;}"
    "var nv='';for(var i=vs;i<ve;i++)nv+=String.fromCharCode(b[i]);"
    "if(!/^v\\d+(\\.\\d+)*$/.test(nv)){setMsg('err','Unrecognized firmware version tag.');return;}"
    "var kb=Math.ceil(f.size/1024),c=cmpVer(nv,curVer);"
    "if(c>0)setMsg('ok','Ready: update '+curVer+' \\u2192 '+nv+' ('+kb+' KB)');"
    "else if(c===0)setMsg('warn','Same version ('+nv+') \\u2014 upload to reinstall ('+kb+' KB)');"
    "else setMsg('warn','Downgrade: '+curVer+' \\u2192 '+nv+' ('+kb+' KB)');"
    "fwOk=true;upBtn.disabled=false;};"
    "rd.onerror=function(){setMsg('err','Could not read selected file.');};"
    "rd.readAsArrayBuffer(f);});"
    "document.getElementById('upForm').addEventListener('submit',function(e){"
    "if(!fwOk){e.preventDefault();return;}"
    "upBtn.disabled=true;upBtn.textContent='Uploading...';});"
    "</script></div></body></html>"
  ));
  res.send(200, "text/html");
}

void handleUpdateUpload() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    otaUploadAuthorized = !isWebAuthEnforced() || server.authenticate(WEB_AUTH_USER, cfg.webPass);
    if (!otaUploadAuthorized) {
      return;
    }
    if (mqttClient.connected()) mqttClient.disconnect();
    suspendDisplay();
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
      Update.printError(Serial);
    }
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (!otaUploadAuthorized) return;
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      Update.printError(Serial);
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (!otaUploadAuthorized) return;
    if (Update.end(true)) {
      Serial.printf("OTA Success: %u bytes\n", upload.totalSize);
    } else {
      Update.printError(Serial);
    }
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    if (!otaUploadAuthorized) return;
    otaUploadAuthorized = false;
    Update.end();
    if (!displaySleeping) resumeDisplay();
  }
  yield();
}

void handleUpdateDone() {
  if (!requireAuth()) {
    otaUploadAuthorized = false;
    return;
  }
  if (!otaUploadAuthorized) {
    server.sendHeader("Connection", "close");
    server.send(403, "text/plain", "Upload not authorized");
    return;
  }
  otaUploadAuthorized = false;
  server.sendHeader("Connection", "close");
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  if (Update.hasError()) {
    String err = "Firmware update failed (error " + String(Update.getError()) + ")";
    server.send(500, "text/plain", err);
    if (!displaySleeping) resumeDisplay();
  } else {
    HttpResponseBuf res(2048);
    res.add(PSTR(
      "<!DOCTYPE html><meta charset=utf-8><meta name=viewport content=\"width=device-width,initial-scale=1\">"
      "<title>Firmware Updated</title>"
      "<body style=\"background:#111317;color:#e6e9ef;font-family:system-ui,-apple-system,sans-serif;text-align:center;padding:40px 20px\">"
      "<h2 style=\"margin:0 0 10px\">Firmware updated</h2>"
      "<p id=\"st\" style=\"color:#8b93a6;margin:0\">Flashing &amp; rebooting... waiting for clock to come back online.</p>"
      "<p id=\"fb\" style=\"display:none;margin-top:22px\">"
      "<a href=\"/\" style=\"color:#e6e9ef;background:#1a1d24;border:1px solid #2c313d;border-radius:8px;padding:10px 18px;text-decoration:none;display:inline-block\">Return to Settings</a></p>"
      "<script>"
      "var st=document.getElementById('st'),fb=document.getElementById('fb'),t0=Date.now(),shown=false;"
      "function poll(){"
      "var el=Date.now()-t0;"
      "if(el>25000&&!shown){shown=true;fb.style.display='block';st.textContent='Taking longer than expected. If the clock IP changed, open its new address.';}"
      "if(el>60000)return;"
      "var ac=(typeof AbortController!=='undefined')?new AbortController():null;"
      "var tm=ac?setTimeout(function(){ac.abort();},2000):null;"
      "fetch('/status?_='+Date.now(),ac?{cache:'no-store',signal:ac.signal}:{cache:'no-store'})"
      ".then(function(r){if(tm)clearTimeout(tm);if(r.ok){st.textContent='Back online! Redirecting...';location.replace('/');}else{setTimeout(poll,1500);}})"
      ".catch(function(){if(tm)clearTimeout(tm);setTimeout(poll,1500);});}"
      "setTimeout(poll,5000);"
      "</script></body>"
    ));
    res.send(200, "text/html");
    scheduleReboot(false, 400);
  }
}

void handleReboot() {
  if (!requireAuth()) return;
  server.sendHeader("Connection", "close");
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  server.send(200, "text/plain", "Rebooting...");
  scheduleReboot(false, 400);
}

void handleResetWifi() {
  if (!requireAuth()) return;
  server.sendHeader("Connection", "close");
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  server.send(200, "text/plain", "Erasing WiFi credentials and rebooting...");
  scheduleReboot(true, 400);
}

// --- Setup & Loop ---
void setup() {
  Serial.begin(115200);
  Serial.println(FW_MARKER);

  display.begin(MATRIX_SCAN_RATE);
  configureMatrixQuirks();
  display.setBrightness(255);
  display.cp437(true);
  display.clearDisplay();
  resumeDisplay();

  LittleFS.begin(true); // Auto-format LittleFS partition on first boot if needed
  loadConfig();
  buildSlugHostname(cfg.deviceName, mdnsHost, sizeof(mdnsHost));

  showStatus("MorphClock", FW_VERSION, "WiFi...");

  WiFi.setHostname(mdnsHost);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(true);

  // Enable DHCP Option 42 NTP capture BEFORE STA connects & receives its DHCP lease
  bool useAutoNtp = (cfg.ntpServer[0] == '\0' || strcmp(cfg.ntpServer, "pool.ntp.org") == 0);
  setSntpDhcpMode(useAutoNtp);

  // Fresh/unconfigured clock: keep setup portal open indefinitely (no timeout race).
  // Previously configured clock: hold portal for 3 minutes, then reboot to retry STA
  // automatically so home power cuts / slow router restarts self-heal.
  {
    wifi_config_t savedStaCfg;
    memset(&savedStaCfg, 0, sizeof(savedStaCfg));
    bool hasSavedWifi = (esp_wifi_get_config(WIFI_IF_STA, &savedStaCfg) == ESP_OK &&
                         savedStaCfg.sta.ssid[0] != '\0');

    WiFiManager wm;
    wm.setHostname(mdnsHost);
    wm.setConnectTimeout(20);
    wm.setConfigPortalTimeout(hasSavedWifi ? 180 : 0);
    wm.setAPCallback([](WiFiManager*) {
      showStatus("MorphClock", "192.168", ".4.1", false, true);
    });

    if (!wm.autoConnect("MorphClock", "MorphClock")) {
      showStatus("WiFi...", "Retrying", "");
      delay(1500);
      suspendDisplay();
      ESP.restart();
    }
  }

  WiFi.onEvent(onWiFiEvent);

  WiFi.setSleep(false);
  showIpOnMatrix();
  unsigned long ipShownAtMs = millis();

  if (MDNS.begin(mdnsHost)) {
    MDNS.addService("http", "tcp", 80);
  }

  // Capture any DHCP Option 42 NTP server before configTzTime() sets slots
  captureDhcpNtp();
  sntp_set_time_sync_notification_cb(onNtpSync);
  configureNtp();

  lastActiveColor = getActiveColor();
  lastColonColor = getColonColor();
  lastRainbowActive = isRainbowActive();
  uint8_t seg = cfg.showSeconds ? 6 : 10;
  int16_t baseY = cfg.showSeconds ? SMALL_BASE_Y : LARGE_BASE_Y;
  const int16_t* baseX = cfg.showSeconds ? SMALL_BASE_X : LARGE_BASE_X;
  int16_t yPos = baseY - cfg.offsetY;

  for (int i = 0; i < NUM_DIGITS; i++) {
    digits[i] = new Digit(&display, 0, baseX[i] + cfg.offsetX, yPos, getDigitColor(i), seg, seg);
    digits[i]->SetBold(cfg.boldFont);
    digits[i]->SetMorphStyle(cfg.morphStyle);
  }

  server.on("/", HTTP_GET, handleRoot);
  server.on("/preview", HTTP_POST, handlePreview);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/revert", HTTP_POST, handleRevert);
  server.on("/settime", HTTP_POST, handleSetTime);
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/info", HTTP_GET, handleInfoPage);
  server.on("/favicon.ico", HTTP_GET, handleFavicon);
  server.on("/wake", HTTP_POST, handleWake);
  server.on("/notify", HTTP_GET, handleNotifyPage);
  server.on("/notify", HTTP_POST, handleNotifyPost);
  server.on("/notify/dismiss", HTTP_POST, handleNotifyDismiss);
  server.on("/notify/dismiss", HTTP_GET, handleNotifyDismiss);
  server.on("/panel", HTTP_GET, handlePanelPage);
  server.on("/panel/test", HTTP_POST, handlePanelTest);
  server.on("/panel/shift", HTTP_POST, handlePanelShift);
  server.on("/panel/save", HTTP_POST, handlePanelSave);
  server.on("/panel/revert", HTTP_POST, handlePanelRevert);
  server.on("/rainbow", HTTP_GET, handleRainbowPage);
  server.on("/rainbow/preview", HTTP_POST, handleRainbowPreview);
  server.on("/rainbow/save", HTTP_POST, handleRainbowSave);
  server.on("/rainbow/revert", HTTP_POST, handleRainbowRevert);
  server.on("/rainbow/defaults", HTTP_POST, handleRainbowDefaults);
  server.on("/auth", HTTP_POST, handleAuthUpdate);
  server.on("/auth/lock", HTTP_POST, handleAuthLock);
  server.on("/reboot", HTTP_POST, handleReboot);
  server.on("/reset-wifi", HTTP_POST, handleResetWifi);
  server.on("/update", HTTP_GET, handleUpdatePage);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);

  // Configure optional MQTT client (unique ID from eFuse MAC; 512B buffer for /notify & /state)
  uint32_t chipTail = (uint32_t)(ESP.getEfuseMac() >> 24) & 0xFFFFFFUL;
  snprintf_P(mqttClientId, sizeof(mqttClientId), PSTR("morphclock-%06X"), (unsigned)chipTail);
  mqttWifiClient.setTimeout(2); // ESP32 WiFiClient::setTimeout takes seconds
  mqttClient.setBufferSize(512);
  mqttClient.setSocketTimeout(2);

  // Wait for first NTP sync (up to 10s); fall back to 12:00 if internet/NTP is unreachable
  unsigned long waitStart = millis();
  while (!ntpSynced && millis() - waitStart < 10000) {
    delay(20);
  }
  if (!ntpSynced && time(nullptr) < 1700000000) {
    setDefaultNoonTime();
  }

  // Guarantee at least 3 seconds total on the IP info screen (measured from when IP first appeared)
  while (millis() - ipShownAtMs < 3000) {
    delay(20);
  }
  {
    DisplayLock lock;
    display.clearDisplay();
  }

  // Start fixed 10-minute post-boot auth grace window right as the HTTP server opens.
  bootAuthStartMs = millis();
  bootGraceExpired = false;

  // Open HTTP server only after setup() completes so requests always run under loop()'s clean stack
  // and port 80 readiness acts as a reliable signal for OTA/reboot /status polling.
  server.begin();
}

void loop() {
  updateBootAuthGrace();

  if (rainbowPreviewOverride && (millis() - rainbowPreviewStartMs >= TEST_TIMEOUT_MS)) {
    rainbowPreviewOverride = false;
    if (clockInitialized && !displaySleeping && testMode == TEST_NONE && !notifyActive) {
      applyDisplayStyle();
    }
  }

  if (pendingReboot) {
    if ((long)(millis() - pendingRebootAtMs) >= 0) {
      if (mqttClient.connected()) mqttClient.disconnect();
      suspendDisplay();
      if (pendingResetWifi) {
        WiFi.disconnect(true, true); // Disconnect & erase saved NVS Wi-Fi credentials
        delay(300);
      } else {
        delay(150);
      }
      ESP.restart();
    }
    delay(10);
    return;
  }

  wifiWatchdogLoop();
  server.handleClient();
  if (pendingReboot) return;
  mqttLoop();

  if (testMode != TEST_NONE) {
    if (millis() - testStartMs >= TEST_TIMEOUT_MS) {
      setTestMode(TEST_NONE);
    }
    return;
  }

  if (notifyActive) {
    stepNotification();
    return;
  }

  time_t now = time(nullptr);
  if (now > 1700000000 && now != lastRenderedEpoch) {
    lastRenderedEpoch = now;
    secondTickMs = millis();

    struct tm t;
    localtime_r(&now, &t);

    int displayHour = t.tm_hour;
    if (!cfg.hour24) {
      displayHour %= 12;
      if (displayHour == 0) displayHour = 12;
    }

    updateNightState(t.tm_hour);

    if (!clockInitialized) {
      clockInitialized = true;
      forceTimeRedraw();
    } else if (!displaySleeping) {
      DisplayLock lock;
      if (cfg.showSeconds && t.tm_sec != prevS) {
        digits[0]->SetValue(t.tm_sec % 10);
        digits[1]->SetValue(t.tm_sec / 10);
        prevS = t.tm_sec;
      }
      if (t.tm_min != prevM) {
        digits[2]->SetValue(t.tm_min % 10);
        digits[3]->SetValue(t.tm_min / 10);
        prevM = t.tm_min;
      }
      if (displayHour != prevH) {
        digits[4]->SetValue(displayHour % 10);
        if (!cfg.leadingZero && displayHour < 10) {
          digits[5]->SetBlank(true);
        } else {
          digits[5]->SetValue(displayHour / 10);
        }
        prevH = displayHour;
      }
    }
  }

  if (clockInitialized && !displaySleeping) {
    static unsigned long lastMorphMs = 0;
    if (millis() - lastMorphMs >= cfg.morphDelay) {
      lastMorphMs = millis();
      DisplayLock lock;
      int firstDigit = cfg.showSeconds ? 0 : 2;
      for (int i = firstDigit; i < NUM_DIGITS; i++) {
        digits[i]->Morph();
      }
    }

    bool colonNow = isColonVisibleNow();
    if (colonNow != lastColonVisible) {
      drawColons(colonNow, lastColonColor);
    }
  }
}
