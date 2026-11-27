#include "TrmnlCoverPoll.h"

#if FREEINK_DEVICE_X4

#include <Arduino.h>
#include <ArduinoJson.h>
#include <BatteryMonitor.h>
#include <BoardConfig.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <SPI.h>
#include <SecureHttpClient.h>
#include <WiFi.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_wifi.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>

#include "TrmnlCoverCodec.h"
#include "WifiCredentialStore.h"

namespace trmnl {
namespace {

constexpr uint32_t RTC_STATE_MAGIC = 0x54524D4Eu;  // "TRMN"
constexpr uint16_t RTC_STATE_VERSION = 1;

constexpr uint16_t FLAG_INVERT_OUTPUT = 1u << 0;
constexpr uint16_t FLAG_INSECURE_TLS = 1u << 1;

constexpr size_t MAX_CONFIG_FILE_BYTES = 2048;
constexpr uint32_t DEFAULT_SLEEP_SEC = 1800;
constexpr uint32_t DEFAULT_MIN_SLEEP_SEC = 60;
constexpr uint32_t DEFAULT_MAX_SLEEP_SEC = 43200;
constexpr uint8_t DEFAULT_MIN_BATTERY_PERCENT = 15;
constexpr uint8_t DEFAULT_MAX_FAILURES = 6;
constexpr unsigned long WIFI_FAST_TIMEOUT_MS = 3500;
constexpr unsigned long WIFI_FULL_TIMEOUT_MS = 6000;
constexpr uint32_t HTTP_TIMEOUT_MS = 8000;

struct TrmnlRtcState {
  uint32_t magic;
  uint16_t version;
  uint16_t flags;

  char url[192];
  char apiKey[64];
  char ssid[33];
  char password[65];
  char etag[64];

  uint8_t bssid[6];
  uint8_t channel;
  uint8_t wifiCacheValid;

  uint8_t localIp[4];
  uint8_t gateway[4];
  uint8_t subnet[4];
  uint8_t dnsIp[4];

  uint8_t displayController;
  uint8_t displayControllerVariant;
  int8_t lastRssi;
  uint8_t consecutiveFailures;

  uint8_t minBatteryPercent;
  uint8_t maxFailures;
  uint16_t lastWakeMs;

  uint32_t defaultSleepSec;
  uint32_t minSleepSec;
  uint32_t maxSleepSec;
  uint32_t lastSleepSec;

  uint32_t wakeCount;
  uint32_t totalAwakeMs;
  uint32_t totalSleepSec;

  uint16_t startBatteryMv;
  uint16_t lastBatteryMv;

  uint32_t crc32;
};

static_assert(sizeof(TrmnlRtcState) <= 640, "Keep TRMNL RTC state compact within ESP32-C3 8 KB RTC SRAM");

// Survives deep sleep while X4 GPIO13 stays latched HIGH; guarded by magic + CRC32.
RTC_NOINIT_ATTR TrmnlRtcState rtcState;

uint32_t computeStateCrc(const TrmnlRtcState& state) {
  return computeCrc32(&state, offsetof(TrmnlRtcState, crc32));
}

bool isRtcStateValid() {
  return rtcState.magic == RTC_STATE_MAGIC && rtcState.version == RTC_STATE_VERSION &&
         rtcState.crc32 == computeStateCrc(rtcState);
}

void commitRtcState() {
  rtcState.magic = RTC_STATE_MAGIC;
  rtcState.version = RTC_STATE_VERSION;
  rtcState.crc32 = computeStateCrc(rtcState);
}

void clearRtcState() {
  rtcState.magic = 0;
  rtcState.crc32 = 0;
}

void copyTruncated(char* dst, size_t dstSize, const char* src) {
  if (!dst || dstSize == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  const size_t n = std::min(std::strlen(src), dstSize - 1u);
  std::memcpy(dst, src, n);
  dst[n] = '\0';
}

void saveIpBytes(uint8_t dst[4], const IPAddress& ip) {
  dst[0] = ip[0];
  dst[1] = ip[1];
  dst[2] = ip[2];
  dst[3] = ip[3];
}

IPAddress loadIpBytes(const uint8_t src[4]) { return IPAddress(src[0], src[1], src[2], src[3]); }

bool isNonZeroIp(const uint8_t ip[4]) { return (ip[0] | ip[1] | ip[2] | ip[3]) != 0; }

// Take a 3-sample median ADC reading before radio/display load to reject isolated spikes.
uint16_t readCleanBatteryMv(const BatteryMonitor& battery) {
  uint16_t a = battery.readMillivolts();
  uint16_t b = battery.readMillivolts();
  uint16_t c = battery.readMillivolts();
  if (a > b) std::swap(a, b);
  return c < a ? a : (c > b ? b : c);
}

bool isPowerButtonPressedNow() {
  const int8_t pin = BoardConfig::ACTIVE.input.power;
  if (pin < 0) return false;
  const bool activeHigh = BoardConfig::ACTIVE.input.powerActiveHigh;
  pinMode(pin, activeHigh ? INPUT_PULLDOWN : INPUT_PULLUP);
  return digitalRead(pin) == (activeHigh ? HIGH : LOW);
}

void snapshotActiveWifi(TrmnlRtcState& state) {
  if (WiFi.status() != WL_CONNECTED) return;
  const uint8_t* bssid = WiFi.BSSID();
  const int32_t ch = WiFi.channel();
  const IPAddress ip = WiFi.localIP();
  const IPAddress gw = WiFi.gatewayIP();
  const IPAddress sn = WiFi.subnetMask();
  const IPAddress dns = WiFi.dnsIP();
  if (!bssid || ch <= 0 || ch > 14 || ip == IPAddress(0, 0, 0, 0)) return;

  std::memcpy(state.bssid, bssid, sizeof(state.bssid));
  state.channel = static_cast<uint8_t>(ch);
  saveIpBytes(state.localIp, ip);
  saveIpBytes(state.gateway, gw);
  saveIpBytes(state.subnet, sn);
  saveIpBytes(state.dnsIp, dns);
  state.lastRssi = static_cast<int8_t>(std::clamp<int>(WiFi.RSSI(), -127, 0));
  state.wifiCacheValid = 1;
}

bool waitForWifiConnect(unsigned long timeoutMs) {
  const unsigned long deadline = millis() + timeoutMs;
  while (WiFi.status() != WL_CONNECTED && millis() < deadline) {
    if (isPowerButtonPressedNow()) return false;
    delay(20);
  }
  return WiFi.status() == WL_CONNECTED;
}

bool connectWifiFast(TrmnlRtcState& state) {
  if (state.ssid[0] == '\0') {
    LOG_ERR("TRMNL", "No WiFi SSID configured");
    return false;
  }

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);

  const int8_t txPower = txPowerQuarterDbmForRssi(state.lastRssi, state.consecutiveFailures);
  if (txPower > 0) {
    esp_wifi_set_max_tx_power(txPower);
  }

  const char* pass = state.password[0] != '\0' ? state.password : nullptr;

  // Fast path: skip channel scan and DHCP using the RTC-cached BSSID, channel, and lease.
  if (state.wifiCacheValid && state.channel >= 1 && state.channel <= 14 && isNonZeroIp(state.localIp)) {
    WiFi.config(loadIpBytes(state.localIp), loadIpBytes(state.gateway), loadIpBytes(state.subnet),
                isNonZeroIp(state.dnsIp) ? loadIpBytes(state.dnsIp) : loadIpBytes(state.gateway));
    WiFi.begin(state.ssid, pass, state.channel, state.bssid);
    if (waitForWifiConnect(WIFI_FAST_TIMEOUT_MS)) {
      WiFi.setSleep(false);
      snapshotActiveWifi(state);
      return true;
    }
    if (isPowerButtonPressedNow()) return false;
    LOG_INF("TRMNL", "Fast WiFi connect missed (ch=%u); falling back to scan + DHCP",
            static_cast<unsigned>(state.channel));
    WiFi.disconnect(false);
  }

  // Fallback path: restore full TX power and DHCP, then refresh the RTC cache on connect.
  if (txPower > 0) {
    esp_wifi_set_max_tx_power(78);  // 19.5 dBm default ceiling
  }
  WiFi.config(IPAddress(0, 0, 0, 0), IPAddress(0, 0, 0, 0), IPAddress(0, 0, 0, 0));
  WiFi.setScanMethod(WIFI_FAST_SCAN);
  WiFi.begin(state.ssid, pass);
  if (!waitForWifiConnect(WIFI_FULL_TIMEOUT_MS)) {
    return false;
  }
  WiFi.setSleep(false);
  snapshotActiveWifi(state);
  return true;
}

void stopWifiNow() {
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    WiFi.mode(WIFI_OFF);
  }
}

void finishWakeAndSleep(HalGPIO& gpio, HalPowerManager& powerManager, const unsigned long wakeStartMs,
                        const uint32_t nextSleepSec, const bool hardPowerOff) {
  const unsigned long elapsed = millis() - wakeStartMs;
  rtcState.lastWakeMs = static_cast<uint16_t>(std::min<unsigned long>(elapsed, UINT16_MAX));
  rtcState.totalAwakeMs += static_cast<uint32_t>(elapsed);

  if (isPowerButtonPressedNow()) {
    LOG_INF("TRMNL", "Power button pressed during timer wake; booting normally");
    return;
  }

  if (hardPowerOff) {
    LOG_INF("TRMNL", "Cutting battery latch (hard power-off)");
    clearRtcState();
    powerManager.startDeepSleep(gpio);
    return;
  }

  rtcState.lastSleepSec = nextSleepSec;
  rtcState.totalSleepSec += nextSleepSec;
  commitRtcState();
  LOG_INF("TRMNL", "Wake #%lu done in %u ms; sleeping %lu s (mv=%u)", static_cast<unsigned long>(rtcState.wakeCount),
          static_cast<unsigned>(rtcState.lastWakeMs), static_cast<unsigned long>(nextSleepSec),
          static_cast<unsigned>(rtcState.lastBatteryMv));
  powerManager.startTimerDeepSleep(gpio, nextSleepSec, /*parkSdBus=*/false);
}

}  // namespace

bool hasPendingTimerWake() {
  return esp_reset_reason() == ESP_RST_DEEPSLEEP && esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER &&
         isRtcStateValid();
}

uint32_t prepareForSleep(HalGPIO& gpio) {
  if (!gpio.deviceIsX4()) {
    clearRtcState();
    return 0;
  }

  std::string raw;
  if (!Storage.exists(CONFIG_PATH) || !Storage.readFileToString("TRMNL", CONFIG_PATH, MAX_CONFIG_FILE_BYTES, raw)) {
    clearRtcState();
    return 0;
  }

  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, raw);
  if (err) {
    LOG_ERR("TRMNL", "Invalid %s: %s", CONFIG_PATH, err.c_str());
    clearRtcState();
    return 0;
  }

  if (!(doc["enabled"] | false)) {
    clearRtcState();
    return 0;
  }

  const bool hadValidState = isRtcStateValid();
  TrmnlRtcState next{};
  if (hadValidState) {
    next = rtcState;
  }

  const char* cfgUrl = doc["url"] | "";
  const char* cfgApiKey = doc["api_key"] | "";
  const char* cfgSsid = doc["ssid"] | "";
  const char* cfgPass = doc["password"] | "";

  // Fall back to CrossPoint's saved WiFi credentials when ssid is omitted from trmnl.json.
  std::string resolvedSsid = cfgSsid;
  std::string resolvedPass = cfgPass;
  if (resolvedSsid.empty()) {
    WIFI_STORE.loadFromFile();
    const std::string lastSsid = WIFI_STORE.getLastConnectedSsid();
    if (!lastSsid.empty()) {
      if (const auto cred = WIFI_STORE.findCredential(lastSsid)) {
        resolvedSsid = cred->ssid;
        resolvedPass = cred->password;
      }
    }
    if (resolvedSsid.empty() && WIFI_STORE.getCredentialCount() > 0) {
      if (const auto cred = WIFI_STORE.getCredentialAt(0)) {
        resolvedSsid = cred->ssid;
        resolvedPass = cred->password;
      }
    }
  }

  // Empty URL is allowed for zero-WiFi ADC quiescent-drain soak testing.
  if (cfgUrl[0] != '\0' && resolvedSsid.empty()) {
    LOG_ERR("TRMNL", "No WiFi SSID in %s or WIFI_STORE; falling back to normal power-off", CONFIG_PATH);
    clearRtcState();
    return 0;
  }

  const bool urlChanged = !hadValidState || std::strcmp(next.url, cfgUrl) != 0;
  const bool ssidChanged = !hadValidState || std::strcmp(next.ssid, resolvedSsid.c_str()) != 0 ||
                           std::strcmp(next.password, resolvedPass.c_str()) != 0;

  copyTruncated(next.url, sizeof(next.url), cfgUrl);
  copyTruncated(next.apiKey, sizeof(next.apiKey), cfgApiKey);
  copyTruncated(next.ssid, sizeof(next.ssid), resolvedSsid.c_str());
  copyTruncated(next.password, sizeof(next.password), resolvedPass.c_str());

  if (urlChanged) {
    next.etag[0] = '\0';
  }
  if (ssidChanged) {
    next.wifiCacheValid = 0;
    next.lastRssi = 0;
  }

  uint16_t flags = 0;
  if (doc["invert"] | false) flags |= FLAG_INVERT_OUTPUT;
  if (doc["insecure_tls"] | true) flags |= FLAG_INSECURE_TLS;
  next.flags = flags;

  next.minSleepSec = clampSleepSeconds(doc["min_sleep_sec"] | DEFAULT_MIN_SLEEP_SEC, ABS_MIN_SLEEP_SEC,
                                       ABS_MAX_SLEEP_SEC);
  next.maxSleepSec = clampSleepSeconds(doc["max_sleep_sec"] | DEFAULT_MAX_SLEEP_SEC, next.minSleepSec,
                                       ABS_MAX_SLEEP_SEC);
  next.defaultSleepSec = clampSleepSeconds(doc["default_sleep_sec"] | DEFAULT_SLEEP_SEC, next.minSleepSec,
                                           next.maxSleepSec);
  const uint32_t initialSleepSec =
      clampSleepSeconds(doc["initial_sleep_sec"] | next.defaultSleepSec, next.minSleepSec, next.maxSleepSec);

  const uint32_t minBat = doc["min_battery_percent"] | DEFAULT_MIN_BATTERY_PERCENT;
  next.minBatteryPercent = static_cast<uint8_t>(std::min<uint32_t>(minBat, 95u));
  const uint32_t maxFail = doc["max_failures"] | DEFAULT_MAX_FAILURES;
  next.maxFailures = static_cast<uint8_t>(std::clamp<uint32_t>(maxFail, 1u, 30u));

  next.displayController = static_cast<uint8_t>(BoardConfig::ACTIVE.displayController);
  next.displayControllerVariant = BoardConfig::ACTIVE.displayControllerVariant;
  next.consecutiveFailures = 0;

  snapshotActiveWifi(next);

  const BatteryMonitor battery;
  const uint16_t mv = readCleanBatteryMv(battery);
  if (!hadValidState || next.startBatteryMv == 0) {
    next.startBatteryMv = mv;
  }
  next.lastBatteryMv = mv;
  next.lastSleepSec = initialSleepSec;

  rtcState = next;
  commitRtcState();

  LOG_INF("TRMNL", "Armed timer deep sleep for %lu s (url=%s, mv=%u)", static_cast<unsigned long>(initialSleepSec),
          next.url[0] != '\0' ? next.url : "<soak-test>", static_cast<unsigned>(mv));
  return initialSleepSec;
}

void runTimerWake(HalGPIO& gpio, HalPowerManager& powerManager, HalDisplay& display) {
  const unsigned long wakeStartMs = millis();

  // Keep BoardConfig pointed at X4 with the cached panel controller so 304 wakes never probe SPI.
  BoardConfig::selectDevice(BoardConfig::Board::XteinkX4);
  BoardConfig::ACTIVE.displayController = static_cast<BoardConfig::DisplayController>(rtcState.displayController);
  BoardConfig::ACTIVE.displayControllerVariant = rtcState.displayControllerVariant;
  pinMode(BAT_GPIO0, INPUT);
  pinMode(UART0_RXD, INPUT);

#ifdef ENABLE_SERIAL_LOG
  Serial.begin(115200);
#if LOG_SERIAL_HAS_TX_TIMEOUT
  logSerial.setTxTimeoutMs(1);
#endif
#endif

  ++rtcState.wakeCount;

  // Sample open-circuit battery voltage before enabling Wi-Fi or the display booster.
  const BatteryMonitor battery;
  const uint16_t batteryMv = readCleanBatteryMv(battery);
  uint16_t batteryPct = 0;
  const bool pctKnown = battery.readPercentageChecked(batteryPct);
  const bool usbConnected = gpio.isUsbConnected();
  rtcState.lastBatteryMv = batteryMv;

  if (pctKnown && batteryPct < rtcState.minBatteryPercent && !usbConnected) {
    LOG_INF("TRMNL", "Battery %u%% (%u mV) below %u%% floor; powering off", static_cast<unsigned>(batteryPct),
            static_cast<unsigned>(batteryMv), static_cast<unsigned>(rtcState.minBatteryPercent));
    finishWakeAndSleep(gpio, powerManager, wakeStartMs, 0, /*hardPowerOff=*/true);
    return;
  }

  // Soak-test mode (empty URL): zero Wi-Fi, zero SPI, pure quiescent drain measurement.
  if (rtcState.url[0] == '\0') {
    LOG_INF("TRMNL", "Soak wake #%lu: %u mV (%u%%), start=%u mV, total_sleep=%lu s",
            static_cast<unsigned long>(rtcState.wakeCount), static_cast<unsigned>(batteryMv),
            static_cast<unsigned>(batteryPct), static_cast<unsigned>(rtcState.startBatteryMv),
            static_cast<unsigned long>(rtcState.totalSleepSec));
    finishWakeAndSleep(gpio, powerManager, wakeStartMs, rtcState.defaultSleepSec, /*hardPowerOff=*/false);
    return;
  }

  // --- Phase 1: Fast Wi-Fi + single HTTP/HTTPS request ---
  auto wireBuf = makeUniqueNoThrow<uint8_t[]>(MAX_WIRE_BYTES);
  if (!wireBuf) {
    LOG_ERR("TRMNL", "OOM allocating %u-byte wire buffer", static_cast<unsigned>(MAX_WIRE_BYTES));
    finishWakeAndSleep(gpio, powerManager, wakeStartMs, rtcState.defaultSleepSec, /*hardPowerOff=*/false);
    return;
  }

  auto requestUrl = makeUniqueNoThrow<char[]>(320);
  if (!requestUrl) {
    LOG_ERR("TRMNL", "OOM allocating request URL buffer");
    finishWakeAndSleep(gpio, powerManager, wakeStartMs, rtcState.defaultSleepSec, /*hardPowerOff=*/false);
    return;
  }

  int httpStatus = -1;
  size_t wireLen = 0;
  bool wireOverflow = false;
  uint32_t nextSleepSec = rtcState.defaultSleepSec;
  FrameEncoding encoding = FrameEncoding::Auto;
  char newEtag[sizeof(rtcState.etag)] = {};

  if (connectWifiFast(rtcState)) {
    const TelemetrySample sample{
        batteryMv,
        static_cast<uint8_t>(std::min<uint16_t>(batteryPct, 100u)),
        rtcState.lastRssi,
        rtcState.lastWakeMs,
        rtcState.wakeCount,
        rtcState.consecutiveFailures,
    };

    if (buildTelemetryUrl(requestUrl.get(), 320, rtcState.url, sample) > 0) {
      freeink::SecureHttpClient http;
      if ((rtcState.flags & FLAG_INSECURE_TLS) != 0) {
        http.setInsecure();
      }
      http.setTimeout(HTTP_TIMEOUT_MS);
      http.setFollowRedirects(2);
      http.setReuse(false);
      http.setUserAgent("CrossPoint-X4-TRMNL/1");

      if (http.begin(requestUrl.get())) {
        char voltHeader[16];
        std::snprintf(voltHeader, sizeof(voltHeader), "%.2f", static_cast<double>(batteryMv) / 1000.0);
        char rssiHeader[12];
        std::snprintf(rssiHeader, sizeof(rssiHeader), "%d", static_cast<int>(rtcState.lastRssi));

        http.addHeader("ID", WiFi.macAddress().c_str());
        if (rtcState.apiKey[0] != '\0') {
          http.addHeader("Access-Token", rtcState.apiKey);
        }
        http.addHeader("Battery-Voltage", voltHeader);
        http.addHeader("RSSI", rssiHeader);
        if (rtcState.etag[0] != '\0') {
          http.addHeader("If-None-Match", rtcState.etag);
        }
        http.addHeader("Accept-Encoding", "deflate");
        http.addHeader("Accept", "application/octet-stream, image/bmp");

        httpStatus = http.GET(
            [&](const uint8_t* data, const size_t len) -> bool {
              if (wireLen + len > MAX_WIRE_BYTES) {
                wireOverflow = true;
                return false;
              }
              std::memcpy(wireBuf.get() + wireLen, data, len);
              wireLen += len;
              return true;
            },
            []() -> bool { return isPowerButtonPressedNow(); });

        if (httpStatus == 200 || httpStatus == 304) {
          std::string sleepHdr = http.getHeader("x-sleep-seconds");
          if (sleepHdr.empty()) sleepHdr = http.getHeader("refresh-rate");
          uint32_t parsedSleep = 0;
          if (!sleepHdr.empty() && parseSleepSeconds(sleepHdr, parsedSleep)) {
            nextSleepSec = clampSleepSeconds(parsedSleep, rtcState.minSleepSec, rtcState.maxSleepSec);
          }

          const std::string etagHdr = http.getHeader("etag");
          if (!etagHdr.empty()) {
            copyTruncated(newEtag, sizeof(newEtag), etagHdr.c_str());
          }
          encoding = parseFrameEncoding(http.getHeader("content-encoding"), http.getHeader("content-type"));

          if (httpStatus == 200 && (!http.responseComplete() || wireOverflow)) {
            LOG_ERR("TRMNL", "Incomplete or oversized frame (len=%u, overflow=%d)", static_cast<unsigned>(wireLen),
                    wireOverflow ? 1 : 0);
            httpStatus = -2;
          }
        }
        http.end();
      }
    }
  } else {
    LOG_ERR("TRMNL", "WiFi connection failed");
  }

  // Tear down Wi-Fi BEFORE initializing SPI or refreshing the e-ink display.
  stopWifiNow();
  requestUrl.reset();

  if (isPowerButtonPressedNow()) {
    wireBuf.reset();
    return;
  }

  // --- Phase 2: Act on response (radio is OFF) ---
  if (httpStatus == 304) {
    rtcState.consecutiveFailures = 0;
    wireBuf.reset();
    LOG_INF("TRMNL", "304 Not Modified; skipping display refresh");
    finishWakeAndSleep(gpio, powerManager, wakeStartMs, nextSleepSec, /*hardPowerOff=*/false);
    return;
  }

  if (httpStatus == 200 && wireLen > 0) {
    // SD_CS (GPIO12) remains held HIGH from sleep, so SPI display traffic never selects the SD card.
    SPI.begin(EPD_SCLK, SPI_MISO, EPD_MOSI, EPD_CS);
    display.begin(/*seamless=*/true);

    uint8_t* fb = display.getFrameBuffer();
    const bool invert = (rtcState.flags & FLAG_INVERT_OUTPUT) != 0;
    const bool decoded = fb != nullptr && decodeCoverFrame(wireBuf.get(), wireLen, encoding, invert, fb, FRAME_BYTES);
    wireBuf.reset();

    if (decoded) {
      display.displayBuffer(HalDisplay::FULL_REFRESH, /*turnOffScreen=*/true);
      display.deepSleep();
      rtcState.consecutiveFailures = 0;
      if (newEtag[0] != '\0') {
        copyTruncated(rtcState.etag, sizeof(rtcState.etag), newEtag);
      }
      LOG_INF("TRMNL", "Updated cover (%u wire bytes)", static_cast<unsigned>(wireLen));
      finishWakeAndSleep(gpio, powerManager, wakeStartMs, nextSleepSec, /*hardPowerOff=*/false);
      return;
    }

    display.deepSleep();
    LOG_ERR("TRMNL", "Frame decode failed (len=%u, encoding=%u)", static_cast<unsigned>(wireLen),
            static_cast<unsigned>(encoding));
  } else {
    wireBuf.reset();
    LOG_ERR("TRMNL", "Poll failed (http=%d)", httpStatus);
  }

  // --- Phase 3: Backoff and away-from-home hard cutoff ---
  if (rtcState.consecutiveFailures < 255) {
    ++rtcState.consecutiveFailures;
  }
  if (rtcState.consecutiveFailures >= 2) {
    // Drop cached BSSID/IP so the next attempt rescans and runs DHCP cleanly.
    rtcState.wifiCacheValid = 0;
  }

  const bool cutPower = !usbConnected && rtcState.consecutiveFailures >= rtcState.maxFailures;
  const uint32_t backoffSec = computeBackoffSleepSeconds(rtcState.defaultSleepSec, rtcState.minSleepSec,
                                                         rtcState.maxSleepSec, rtcState.consecutiveFailures);
  finishWakeAndSleep(gpio, powerManager, wakeStartMs, backoffSec, cutPower);
}

}  // namespace trmnl

#endif  // FREEINK_DEVICE_X4
