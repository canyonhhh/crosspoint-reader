#include "TrmnlCoverCodec.h"

#include <InflateStream.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace trmnl {
namespace {

bool equalsIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

bool containsIgnoreCase(std::string_view haystack, std::string_view needle) {
  if (needle.empty() || needle.size() > haystack.size()) return false;
  for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
    if (equalsIgnoreCase(haystack.substr(i, needle.size()), needle)) return true;
  }
  return false;
}

uint16_t readLe16(const uint8_t* p) {
  uint16_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

uint32_t readLe32(const uint8_t* p) {
  uint32_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

int32_t readLeS32(const uint8_t* p) {
  int32_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

void invertBuffer(uint8_t* buf, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    buf[i] = static_cast<uint8_t>(~buf[i]);
  }
}

bool hasZlibHeader(const uint8_t* data, size_t len) {
  if (len < 2) return false;
  const uint8_t cmf = data[0];
  const uint8_t flg = data[1];
  if ((cmf & 0x0Fu) != 8u) return false;
  if ((cmf >> 4) > 7u) return false;
  return (((static_cast<uint16_t>(cmf) << 8) | flg) % 31u) == 0u;
}

bool decodeBmp1Bit(const uint8_t* wire, size_t wireLen, bool invertOutput, uint8_t* frameBuffer) {
  // Minimum 14-byte BITMAPFILEHEADER + 40-byte BITMAPINFOHEADER.
  if (wireLen < 54 || wire[0] != 'B' || wire[1] != 'M') return false;

  const uint32_t dataOffset = readLe32(wire + 10);
  const uint32_t dibSize = readLe32(wire + 14);
  if (dibSize < 40 || static_cast<size_t>(14u) + dibSize > wireLen) return false;

  const int32_t width = readLeS32(wire + 18);
  const int32_t rawHeight = readLeS32(wire + 22);
  const uint16_t planes = readLe16(wire + 26);
  const uint16_t bpp = readLe16(wire + 28);
  const uint32_t compression = readLe32(wire + 30);

  const bool topDown = rawHeight < 0;
  const int32_t height = topDown ? -rawHeight : rawHeight;
  // Landscape matches the panel; portrait (480x800, like /sleep.bmp) is rotated like GfxRenderer::Portrait.
  const bool portrait = width == FRAME_HEIGHT && height == FRAME_WIDTH;
  const bool landscape = width == FRAME_WIDTH && height == FRAME_HEIGHT;
  if ((!portrait && !landscape) || planes != 1 || bpp != 1 || compression != 0) {
    return false;
  }

  // BMP scanlines are padded to 4-byte boundaries.
  const size_t rowBytes = static_cast<size_t>(width) / 8u;
  const size_t rowStride = ((rowBytes + 3u) / 4u) * 4u;
  if (dataOffset > wireLen || wireLen - dataOffset < rowStride * static_cast<size_t>(height)) {
    return false;
  }

  // Inspect the 2-entry BGRA palette when present so bit=1 maps to white (EInkDisplay polarity).
  bool bitOneIsBlack = false;
  const size_t paletteOffset = static_cast<size_t>(14u) + dibSize;
  if (dataOffset >= paletteOffset + 8u) {
    const uint8_t* c0 = wire + paletteOffset;
    const uint8_t* c1 = wire + paletteOffset + 4u;
    const uint32_t luma0 = static_cast<uint32_t>(c0[0]) + c0[1] + c0[2];
    const uint32_t luma1 = static_cast<uint32_t>(c1[0]) + c1[1] + c1[2];
    bitOneIsBlack = luma0 > luma1;
  }
  const bool flipBits = bitOneIsBlack != invertOutput;

  const uint8_t* pixels = wire + dataOffset;
  if (portrait) {
    // Portrait logical (lx, ly) lands on panel pixel (px = ly, py = FRAME_HEIGHT - 1 - lx).
    for (uint16_t py = 0; py < FRAME_HEIGHT; ++py) {
      const uint16_t lx = static_cast<uint16_t>(FRAME_HEIGHT - 1u - py);
      const uint8_t srcMask = static_cast<uint8_t>(0x80u >> (lx & 7u));
      const size_t srcCol = lx >> 3;
      uint8_t* dst = frameBuffer + static_cast<size_t>(py) * FRAME_ROW_BYTES;
      for (uint16_t xb = 0; xb < FRAME_ROW_BYTES; ++xb) {
        uint8_t out = 0;
        for (uint8_t bit = 0; bit < 8; ++bit) {
          const uint16_t ly = static_cast<uint16_t>(xb * 8u + bit);
          const uint16_t srcRow = topDown ? ly : static_cast<uint16_t>(FRAME_WIDTH - 1u - ly);
          if (pixels[static_cast<size_t>(srcRow) * rowStride + srcCol] & srcMask) out |= static_cast<uint8_t>(0x80u >> bit);
        }
        dst[xb] = flipBits ? static_cast<uint8_t>(~out) : out;
      }
    }
    return true;
  }

  for (uint16_t y = 0; y < FRAME_HEIGHT; ++y) {
    const uint16_t srcRow = topDown ? y : static_cast<uint16_t>(FRAME_HEIGHT - 1u - y);
    const uint8_t* src = pixels + static_cast<size_t>(srcRow) * rowStride;
    uint8_t* dst = frameBuffer + static_cast<size_t>(y) * FRAME_ROW_BYTES;
    if (flipBits) {
      for (uint16_t x = 0; x < FRAME_ROW_BYTES; ++x) {
        dst[x] = static_cast<uint8_t>(~src[x]);
      }
    } else {
      std::memcpy(dst, src, FRAME_ROW_BYTES);
    }
  }
  return true;
}

bool inflateToFrame(const uint8_t* wire, size_t wireLen, bool zlibWrapped, bool invertOutput, uint8_t* frameBuffer) {
  InflateStream inflate;
  // One-shot mode resolves back-references directly inside the 48 KB framebuffer (no 32 KB window).
  if (!inflate.init(false)) return false;
  if (zlibWrapped) inflate.setZlibWrapped();
  inflate.setSource(wire, wireLen);
  if (!inflate.read(frameBuffer, FRAME_BYTES)) return false;
  if (invertOutput) invertBuffer(frameBuffer, FRAME_BYTES);
  return true;
}

}  // namespace

FrameEncoding parseFrameEncoding(std::string_view contentEncoding, std::string_view contentType) {
  if (containsIgnoreCase(contentEncoding, "deflate")) return FrameEncoding::Deflate;
  if (containsIgnoreCase(contentEncoding, "zlib")) return FrameEncoding::Zlib;
  if (containsIgnoreCase(contentType, "image/bmp") || containsIgnoreCase(contentType, "image/x-ms-bmp")) {
    return FrameEncoding::Bmp;
  }
  if (containsIgnoreCase(contentType, "+zlib")) return FrameEncoding::Zlib;
  if (containsIgnoreCase(contentType, "+deflate")) return FrameEncoding::Deflate;
  return FrameEncoding::Auto;
}

bool decodeCoverFrame(const uint8_t* wire, size_t wireLen, FrameEncoding encoding, bool invertOutput,
                      uint8_t* frameBuffer, size_t frameBufferSize) {
  if (!wire || wireLen == 0 || !frameBuffer || frameBufferSize < FRAME_BYTES) return false;

  switch (encoding) {
    case FrameEncoding::Bmp:
      return decodeBmp1Bit(wire, wireLen, invertOutput, frameBuffer);

    case FrameEncoding::Raw:
      if (wireLen != FRAME_BYTES) return false;
      std::memcpy(frameBuffer, wire, FRAME_BYTES);
      if (invertOutput) invertBuffer(frameBuffer, FRAME_BYTES);
      return true;

    case FrameEncoding::Zlib:
      return inflateToFrame(wire, wireLen, true, invertOutput, frameBuffer);

    case FrameEncoding::Deflate:
      // HTTP "Content-Encoding: deflate" is RFC 1950 zlib in standard servers, though some
      // custom endpoints emit raw RFC 1951 deflate; try zlib first when the header matches.
      if (hasZlibHeader(wire, wireLen) && inflateToFrame(wire, wireLen, true, invertOutput, frameBuffer)) {
        return true;
      }
      return inflateToFrame(wire, wireLen, false, invertOutput, frameBuffer);

    case FrameEncoding::Auto:
    default:
      if (wireLen >= 54 && wire[0] == 'B' && wire[1] == 'M') {
        return decodeBmp1Bit(wire, wireLen, invertOutput, frameBuffer);
      }
      if (wireLen == FRAME_BYTES) {
        std::memcpy(frameBuffer, wire, FRAME_BYTES);
        if (invertOutput) invertBuffer(frameBuffer, FRAME_BYTES);
        return true;
      }
      if (hasZlibHeader(wire, wireLen) && inflateToFrame(wire, wireLen, true, invertOutput, frameBuffer)) {
        return true;
      }
      return inflateToFrame(wire, wireLen, false, invertOutput, frameBuffer);
  }
}

bool parseSleepSeconds(std::string_view value, uint32_t& outSeconds) {
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
    value.remove_prefix(1);
  }
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
    value.remove_suffix(1);
  }
  if (value.empty()) return false;

  uint64_t acc = 0;
  for (const char ch : value) {
    if (ch < '0' || ch > '9') return false;
    acc = acc * 10u + static_cast<uint64_t>(ch - '0');
    if (acc > UINT32_MAX) {
      outSeconds = UINT32_MAX;
      return true;
    }
  }
  outSeconds = static_cast<uint32_t>(acc);
  return true;
}

uint32_t clampSleepSeconds(uint32_t requested, uint32_t minSec, uint32_t maxSec) {
  const uint32_t lo = std::clamp(minSec, ABS_MIN_SLEEP_SEC, ABS_MAX_SLEEP_SEC);
  const uint32_t hi = std::clamp(std::max(maxSec, lo), lo, ABS_MAX_SLEEP_SEC);
  return std::clamp(requested, lo, hi);
}

uint32_t computeBackoffSleepSeconds(uint32_t baseSec, uint32_t minSec, uint32_t maxSec, uint8_t consecutiveFailures) {
  const uint32_t clampedBase = clampSleepSeconds(baseSec, minSec, maxSec);
  if (consecutiveFailures <= 1) return clampedBase;

  const uint8_t shift = static_cast<uint8_t>(std::min<uint8_t>(consecutiveFailures - 1u, 5u));
  const uint64_t scaled = static_cast<uint64_t>(clampedBase) << shift;
  const uint32_t bounded = scaled > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(scaled);
  return clampSleepSeconds(bounded, minSec, maxSec);
}

int8_t txPowerQuarterDbmForRssi(int8_t lastRssi, uint8_t consecutiveFailures) {
  if (consecutiveFailures > 0 || lastRssi >= 0) return 0;
  if (lastRssi >= -55) return 44;  // 11 dBm
  if (lastRssi >= -67) return 56;  // 14 dBm
  return 0;                        // default maximum TX power
}

size_t buildTelemetryUrl(char* out, size_t outSize, const char* baseUrl, const TelemetrySample& sample) {
  if (!out || outSize == 0 || !baseUrl || baseUrl[0] == '\0') return 0;
  const char sep = std::strchr(baseUrl, '?') ? '&' : '?';
  const int written = std::snprintf(out, outSize, "%s%cmv=%u&pct=%u&rssi=%d&wake_ms=%u&wakes=%lu&fail=%u", baseUrl, sep,
                                    static_cast<unsigned>(sample.batteryMv),
                                    static_cast<unsigned>(sample.batteryPercent), static_cast<int>(sample.rssi),
                                    static_cast<unsigned>(sample.lastWakeMs),
                                    static_cast<unsigned long>(sample.wakeCount),
                                    static_cast<unsigned>(sample.consecutiveFailures));
  if (written < 0 || static_cast<size_t>(written) >= outSize) {
    out[0] = '\0';
    return 0;
  }
  return static_cast<size_t>(written);
}

uint32_t computeCrc32(const void* data, size_t len) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; ++i) {
    crc ^= bytes[i];
    for (int bit = 0; bit < 8; ++bit) {
      const uint32_t mask = static_cast<uint32_t>(-(static_cast<int32_t>(crc & 1u)));
      crc = (crc >> 1) ^ (0xEDB88320u & mask);
    }
  }
  return ~crc;
}

}  // namespace trmnl
