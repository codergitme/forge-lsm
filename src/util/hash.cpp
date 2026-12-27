#include "util/hash.h"

#include "util/coding.h"

namespace forge {

uint32_t Hash(const char* data, size_t n, uint32_t seed) {
  static constexpr uint32_t m = 0xc6a4a793U;
  static constexpr uint32_t r = 24;
  const char* limit = data + n;
  uint32_t h = seed ^ (static_cast<uint32_t>(n) * m);

  while (data + 4 <= limit) {
    uint32_t w = DecodeFixed32(data);
    data += 4;
    h += w;
    h *= m;
    h ^= (h >> 16);
  }

  switch (limit - data) {
    case 3:
      h += static_cast<uint8_t>(data[2]) << 16;
      [[fallthrough]];
    case 2:
      h += static_cast<uint8_t>(data[1]) << 8;
      [[fallthrough]];
    case 1:
      h += static_cast<uint8_t>(data[0]);
      h *= m;
      h ^= (h >> r);
      break;
    default:
      break;
  }

  return h;
}

}  // namespace forge
