#include <gtest/gtest.h>
#include <zlib.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include "TrmnlCoverCodec.h"

namespace {

std::vector<uint8_t> makeTestFrame() {
  std::vector<uint8_t> frame(trmnl::FRAME_BYTES, 0xFF);
  for (uint16_t y = 0; y < trmnl::FRAME_HEIGHT; ++y) {
    for (uint16_t x = 0; x < trmnl::FRAME_ROW_BYTES; ++x) {
      // Structured dashboard-like pattern so compression tests exercise real LZ77 back-references.
      const uint8_t v = (y % 16 == 0 || x == 0 || x == trmnl::FRAME_ROW_BYTES - 1) ? 0x00 : ((y + x) % 7 == 0 ? 0xAA : 0xFF);
      frame[static_cast<size_t>(y) * trmnl::FRAME_ROW_BYTES + x] = v;
    }
  }
  return frame;
}

std::vector<uint8_t> compressZlib(const std::vector<uint8_t>& input, bool rawDeflate) {
  z_stream zs{};
  const int windowBits = rawDeflate ? -MAX_WBITS : MAX_WBITS;
  EXPECT_EQ(deflateInit2(&zs, Z_BEST_COMPRESSION, Z_DEFLATED, windowBits, 8, Z_DEFAULT_STRATEGY), Z_OK);

  std::vector<uint8_t> out(deflateBound(&zs, static_cast<uLong>(input.size())));
  zs.next_in = const_cast<Bytef*>(input.data());
  zs.avail_in = static_cast<uInt>(input.size());
  zs.next_out = out.data();
  zs.avail_out = static_cast<uInt>(out.size());
  EXPECT_EQ(deflate(&zs, Z_FINISH), Z_STREAM_END);
  out.resize(zs.total_out);
  deflateEnd(&zs);
  return out;
}

void writeLe16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, sizeof(v)); }
void writeLe32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, sizeof(v)); }
void writeLeS32(uint8_t* p, int32_t v) { std::memcpy(p, &v, sizeof(v)); }

std::vector<uint8_t> makeBmp1Bit(const std::vector<uint8_t>& frame, bool topDown, bool bitOneIsBlack) {
  constexpr size_t headerBytes = 14 + 40 + 8;  // file header + BITMAPINFOHEADER + 2-entry BGRA palette
  std::vector<uint8_t> bmp(headerBytes + trmnl::FRAME_BYTES, 0);

  bmp[0] = 'B';
  bmp[1] = 'M';
  writeLe32(bmp.data() + 2, static_cast<uint32_t>(bmp.size()));
  writeLe32(bmp.data() + 10, static_cast<uint32_t>(headerBytes));

  writeLe32(bmp.data() + 14, 40);
  writeLeS32(bmp.data() + 18, trmnl::FRAME_WIDTH);
  writeLeS32(bmp.data() + 22, topDown ? -static_cast<int32_t>(trmnl::FRAME_HEIGHT) : trmnl::FRAME_HEIGHT);
  writeLe16(bmp.data() + 26, 1);
  writeLe16(bmp.data() + 28, 1);
  writeLe32(bmp.data() + 30, 0);
  writeLe32(bmp.data() + 34, static_cast<uint32_t>(trmnl::FRAME_BYTES));
  writeLe32(bmp.data() + 46, 2);

  // Palette entry 0 and entry 1 (BGRA).
  uint8_t* pal = bmp.data() + 54;
  if (bitOneIsBlack) {
    pal[0] = 0xFF;
    pal[1] = 0xFF;
    pal[2] = 0xFF;
  } else {
    pal[4] = 0xFF;
    pal[5] = 0xFF;
    pal[6] = 0xFF;
  }

  uint8_t* pixels = bmp.data() + headerBytes;
  for (uint16_t y = 0; y < trmnl::FRAME_HEIGHT; ++y) {
    const uint16_t dstRow = topDown ? y : static_cast<uint16_t>(trmnl::FRAME_HEIGHT - 1u - y);
    const uint8_t* src = frame.data() + static_cast<size_t>(y) * trmnl::FRAME_ROW_BYTES;
    uint8_t* dst = pixels + static_cast<size_t>(dstRow) * trmnl::FRAME_ROW_BYTES;
    for (uint16_t x = 0; x < trmnl::FRAME_ROW_BYTES; ++x) {
      dst[x] = bitOneIsBlack ? static_cast<uint8_t>(~src[x]) : src[x];
    }
  }
  return bmp;
}

}  // namespace

TEST(TrmnlCoverCodecTest, DecodesRawFrameAndInverts) {
  const auto expected = makeTestFrame();
  std::vector<uint8_t> out(trmnl::FRAME_BYTES, 0);

  ASSERT_TRUE(trmnl::decodeCoverFrame(expected.data(), expected.size(), trmnl::FrameEncoding::Raw, false, out.data(),
                                      out.size()));
  EXPECT_EQ(out, expected);

  ASSERT_TRUE(trmnl::decodeCoverFrame(expected.data(), expected.size(), trmnl::FrameEncoding::Auto, true, out.data(),
                                      out.size()));
  for (size_t i = 0; i < out.size(); ++i) {
    EXPECT_EQ(out[i], static_cast<uint8_t>(~expected[i]));
  }
}

TEST(TrmnlCoverCodecTest, DecodesZlibAndRawDeflateFrames) {
  const auto expected = makeTestFrame();
  const auto zlibWire = compressZlib(expected, /*rawDeflate=*/false);
  const auto rawWire = compressZlib(expected, /*rawDeflate=*/true);
  ASSERT_LT(zlibWire.size(), 10000u);
  ASSERT_LT(rawWire.size(), 10000u);

  std::vector<uint8_t> out(trmnl::FRAME_BYTES, 0);
  ASSERT_TRUE(trmnl::decodeCoverFrame(zlibWire.data(), zlibWire.size(), trmnl::FrameEncoding::Deflate, false,
                                      out.data(), out.size()));
  EXPECT_EQ(out, expected);

  std::fill(out.begin(), out.end(), 0);
  ASSERT_TRUE(trmnl::decodeCoverFrame(rawWire.data(), rawWire.size(), trmnl::FrameEncoding::Deflate, false, out.data(),
                                      out.size()));
  EXPECT_EQ(out, expected);

  std::fill(out.begin(), out.end(), 0);
  ASSERT_TRUE(trmnl::decodeCoverFrame(zlibWire.data(), zlibWire.size(), trmnl::FrameEncoding::Auto, false, out.data(),
                                      out.size()));
  EXPECT_EQ(out, expected);
}

TEST(TrmnlCoverCodecTest, RejectsTruncatedOrCorruptCompressedPayload) {
  const auto expected = makeTestFrame();
  auto zlibWire = compressZlib(expected, /*rawDeflate=*/false);
  zlibWire.resize(zlibWire.size() / 2);

  std::vector<uint8_t> out(trmnl::FRAME_BYTES, 0);
  EXPECT_FALSE(trmnl::decodeCoverFrame(zlibWire.data(), zlibWire.size(), trmnl::FrameEncoding::Zlib, false, out.data(),
                                       out.size()));
}

TEST(TrmnlCoverCodecTest, Decodes1BitBmpTopDownBottomUpAndBothPalettes) {
  const auto expected = makeTestFrame();
  std::vector<uint8_t> out(trmnl::FRAME_BYTES, 0);

  for (const bool topDown : {false, true}) {
    for (const bool bitOneIsBlack : {false, true}) {
      const auto bmp = makeBmp1Bit(expected, topDown, bitOneIsBlack);
      std::fill(out.begin(), out.end(), 0);
      ASSERT_TRUE(trmnl::decodeCoverFrame(bmp.data(), bmp.size(), trmnl::FrameEncoding::Auto, false, out.data(),
                                          out.size()))
          << "topDown=" << topDown << " bitOneIsBlack=" << bitOneIsBlack;
      EXPECT_EQ(out, expected);
    }
  }
}

TEST(TrmnlCoverCodecTest, RotatesPortraitBmpLikeRendererPortrait) {
  // 480x800 bottom-up BMP, palette 0=black 1=white, all black except logical (lx=0, ly=0) and (lx=479, ly=799).
  constexpr size_t headerBytes = 62;
  constexpr size_t rowStride = 60;
  std::vector<uint8_t> bmp(headerBytes + rowStride * 800, 0);
  bmp[0] = 'B';
  bmp[1] = 'M';
  writeLe32(bmp.data() + 10, headerBytes);
  writeLe32(bmp.data() + 14, 40);
  writeLeS32(bmp.data() + 18, 480);
  writeLeS32(bmp.data() + 22, 800);
  writeLe16(bmp.data() + 26, 1);
  writeLe16(bmp.data() + 28, 1);
  bmp[58] = bmp[59] = bmp[60] = 0xFF;  // entry 1 = white
  uint8_t* px = bmp.data() + headerBytes;
  px[799 * rowStride + 0] = 0x80;  // logical top-left (ly=0 is the last bottom-up row)
  px[0 * rowStride + 59] = 0x01;   // logical bottom-right

  std::vector<uint8_t> out(trmnl::FRAME_BYTES, 0xAA);
  ASSERT_TRUE(
      trmnl::decodeCoverFrame(bmp.data(), bmp.size(), trmnl::FrameEncoding::Bmp, false, out.data(), out.size()));
  // (lx=0, ly=0) -> panel (px=0, py=479); (lx=479, ly=799) -> panel (px=799, py=0).
  EXPECT_EQ(out[479 * trmnl::FRAME_ROW_BYTES + 0], 0x80);
  EXPECT_EQ(out[0 * trmnl::FRAME_ROW_BYTES + 99], 0x01);
  size_t whiteBits = 0;
  for (const uint8_t b : out) whiteBits += static_cast<size_t>(__builtin_popcount(b));
  EXPECT_EQ(whiteBits, 2u);
}

TEST(TrmnlCoverCodecTest, RejectsInvalidBmpGeometryOrDepth) {
  const auto expected = makeTestFrame();
  auto bmp = makeBmp1Bit(expected, false, false);
  writeLe16(bmp.data() + 28, 4);  // 4-bit instead of 1-bit

  std::vector<uint8_t> out(trmnl::FRAME_BYTES, 0);
  EXPECT_FALSE(
      trmnl::decodeCoverFrame(bmp.data(), bmp.size(), trmnl::FrameEncoding::Bmp, false, out.data(), out.size()));
}

TEST(TrmnlCoverCodecTest, ParsesEncodingHeaders) {
  EXPECT_EQ(trmnl::parseFrameEncoding("deflate", "application/octet-stream"), trmnl::FrameEncoding::Deflate);
  EXPECT_EQ(trmnl::parseFrameEncoding("", "image/bmp"), trmnl::FrameEncoding::Bmp);
  EXPECT_EQ(trmnl::parseFrameEncoding("", "application/octet-stream+zlib"), trmnl::FrameEncoding::Zlib);
  EXPECT_EQ(trmnl::parseFrameEncoding("", "application/octet-stream"), trmnl::FrameEncoding::Auto);
}

TEST(TrmnlCoverCodecTest, SleepParsingClampingAndBackoff) {
  uint32_t sec = 0;
  EXPECT_TRUE(trmnl::parseSleepSeconds(" 1800 ", sec));
  EXPECT_EQ(sec, 1800u);
  EXPECT_FALSE(trmnl::parseSleepSeconds("", sec));
  EXPECT_FALSE(trmnl::parseSleepSeconds("-10", sec));
  EXPECT_FALSE(trmnl::parseSleepSeconds("12s", sec));

  EXPECT_EQ(trmnl::clampSleepSeconds(5, 60, 3600), 60u);
  EXPECT_EQ(trmnl::clampSleepSeconds(999999, 60, 43200), 43200u);
  EXPECT_EQ(trmnl::clampSleepSeconds(10, 5, 100000), trmnl::ABS_MIN_SLEEP_SEC);

  EXPECT_EQ(trmnl::computeBackoffSleepSeconds(900, 60, 14400, 1), 900u);
  EXPECT_EQ(trmnl::computeBackoffSleepSeconds(900, 60, 14400, 2), 1800u);
  EXPECT_EQ(trmnl::computeBackoffSleepSeconds(900, 60, 14400, 3), 3600u);
  EXPECT_EQ(trmnl::computeBackoffSleepSeconds(900, 60, 14400, 6), 14400u);
}

TEST(TrmnlCoverCodecTest, AdaptiveTxPowerAndTelemetryUrl) {
  EXPECT_EQ(trmnl::txPowerQuarterDbmForRssi(-48, 0), 44);
  EXPECT_EQ(trmnl::txPowerQuarterDbmForRssi(-62, 0), 56);
  EXPECT_EQ(trmnl::txPowerQuarterDbmForRssi(-75, 0), 0);
  EXPECT_EQ(trmnl::txPowerQuarterDbmForRssi(-45, 1), 0);  // full power on retry
  EXPECT_EQ(trmnl::txPowerQuarterDbmForRssi(0, 0), 0);    // unknown RSSI

  trmnl::TelemetrySample s{3942, 78, -58, 912, 14, 0};
  char buf[256];
  const size_t n1 = trmnl::buildTelemetryUrl(buf, sizeof(buf), "https://trmnl.example/api/x4", s);
  ASSERT_GT(n1, 0u);
  EXPECT_STREQ(buf, "https://trmnl.example/api/x4?mv=3942&pct=78&rssi=-58&wake_ms=912&wakes=14&fail=0");

  const size_t n2 = trmnl::buildTelemetryUrl(buf, sizeof(buf), "https://trmnl.example/api/x4?slot=1", s);
  ASSERT_GT(n2, 0u);
  EXPECT_STREQ(buf, "https://trmnl.example/api/x4?slot=1&mv=3942&pct=78&rssi=-58&wake_ms=912&wakes=14&fail=0");

  char tiny[16];
  EXPECT_EQ(trmnl::buildTelemetryUrl(tiny, sizeof(tiny), "https://trmnl.example/api/x4", s), 0u);
}

TEST(TrmnlCoverCodecTest, Crc32MatchesStandardVector) {
  const char* msg = "123456789";
  EXPECT_EQ(trmnl::computeCrc32(msg, 9), 0xCBF43926u);
}
