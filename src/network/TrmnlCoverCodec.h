#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace trmnl {

constexpr uint16_t FRAME_WIDTH = 800;
constexpr uint16_t FRAME_HEIGHT = 480;
constexpr uint16_t FRAME_ROW_BYTES = FRAME_WIDTH / 8;  // 100 bytes/row
constexpr size_t FRAME_BYTES = static_cast<size_t>(FRAME_ROW_BYTES) * FRAME_HEIGHT;
// Upper bound for one wire frame: covers 48,000-byte raw frames, 1-bit 800x480 BMPs
// (typically 48,062 bytes), and deflate/zlib frames (typically 4-12 KB).
constexpr size_t MAX_WIRE_BYTES = 49152;

constexpr uint32_t ABS_MIN_SLEEP_SEC = 30;
constexpr uint32_t ABS_MAX_SLEEP_SEC = 86400;

enum class FrameEncoding : uint8_t {
  Auto,
  Raw,
  Deflate,
  Zlib,
  Bmp,
};

struct TelemetrySample {
  uint16_t batteryMv = 0;
  uint8_t batteryPercent = 0;
  int8_t rssi = 0;
  uint16_t lastWakeMs = 0;
  uint32_t wakeCount = 0;
  uint8_t consecutiveFailures = 0;
};

// Map HTTP Content-Encoding / Content-Type headers to a frame encoding hint.
FrameEncoding parseFrameEncoding(std::string_view contentEncoding, std::string_view contentType);

// Decode a raw 1-bit, deflate/zlib 1-bit, or 1-bit 800x480 BMP wire payload
// directly into an EInkDisplay framebuffer (MSB-first, 1=white, 0=black).
bool decodeCoverFrame(const uint8_t* wire, size_t wireLen, FrameEncoding encoding, bool invertOutput,
                      uint8_t* frameBuffer, size_t frameBufferSize);

// Parse an unsigned decimal sleep interval header value (e.g. X-Sleep-Seconds / Refresh-Rate).
bool parseSleepSeconds(std::string_view value, uint32_t& outSeconds);

// Clamp a requested sleep duration within [minSec, maxSec] and absolute safety bounds.
uint32_t clampSleepSeconds(uint32_t requested, uint32_t minSec, uint32_t maxSec);

// Exponential backoff for consecutive poll failures (1x, 2x, 4x, ...), clamped to [minSec, maxSec].
uint32_t computeBackoffSleepSeconds(uint32_t baseSec, uint32_t minSec, uint32_t maxSec, uint8_t consecutiveFailures);

// Select Wi-Fi TX power cap in 0.25 dBm units based on the previous wake's RSSI.
// Returns 0 to keep the SoC default maximum TX power (weak/unknown RSSI or retry).
int8_t txPowerQuarterDbmForRssi(int8_t lastRssi, uint8_t consecutiveFailures);

// Append battery and timing telemetry query parameters to baseUrl into out.
// Returns written length (excluding null terminator), or 0 if out cannot fit the URL.
size_t buildTelemetryUrl(char* out, size_t outSize, const char* baseUrl, const TelemetrySample& sample);

// Standard IEEE 802.3 CRC-32 for validating RTC_NOINIT state across wakes.
uint32_t computeCrc32(const void* data, size_t len);

}  // namespace trmnl
