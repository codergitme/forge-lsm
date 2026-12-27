#include "util/crc32c.h"

#include <array>

namespace forge::crc32c {

namespace {

// Standard Castagnoli polynomial (reversed).
constexpr uint32_t kPoly = 0x82f63b78U;

constexpr std::array<std::array<uint32_t, 256>, 8> BuildTables() {
  std::array<std::array<uint32_t, 256>, 8> tables{};
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t crc = i;
    for (int j = 0; j < 8; ++j) {
      crc = (crc & 1U) ? ((crc >> 1) ^ kPoly) : (crc >> 1);
    }
    tables[0][i] = crc;
  }
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t crc = tables[0][i];
    for (int k = 1; k < 8; ++k) {
      crc = (crc >> 8) ^ tables[0][crc & 0xffU];
      tables[k][i] = crc;
    }
  }
  return tables;
}

constexpr auto kTables = BuildTables();

inline uint32_t ReadLE32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

}  // namespace

uint32_t Extend(uint32_t init_crc, const char* data, size_t n) {
  const uint8_t* p = reinterpret_cast<const uint8_t*>(data);
  const uint8_t* end = p + n;
  uint32_t crc = init_crc ^ 0xffffffffU;

  // Slicing-by-8 fast path.
  while (p + 8 <= end) {
    const uint32_t one = ReadLE32(p) ^ crc;
    const uint32_t two = ReadLE32(p + 4);
    crc = kTables[7][one & 0xffU] ^ kTables[6][(one >> 8) & 0xffU] ^
          kTables[5][(one >> 16) & 0xffU] ^ kTables[4][(one >> 24) & 0xffU] ^
          kTables[3][two & 0xffU] ^ kTables[2][(two >> 8) & 0xffU] ^
          kTables[1][(two >> 16) & 0xffU] ^ kTables[0][(two >> 24) & 0xffU];
    p += 8;
  }

  // Remaining bytes.
  while (p < end) {
    crc = kTables[0][(crc ^ *p) & 0xffU] ^ (crc >> 8);
    ++p;
  }

  return crc ^ 0xffffffffU;
}

}  // namespace forge::crc32c
