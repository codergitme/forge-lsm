#ifndef FORGE_UTIL_CRC32C_H_
#define FORGE_UTIL_CRC32C_H_

#include <cstddef>
#include <cstdint>

namespace forge::crc32c {

/// Returns the CRC32C of concat(A, data[0, n-1]) where init_crc is CRC32C(A).
uint32_t Extend(uint32_t init_crc, const char* data, size_t n);

/// Returns the CRC32C of data[0, n-1].
inline uint32_t Value(const char* data, size_t n) {
  return Extend(0, data, n);
}

static constexpr uint32_t kMaskDelta = 0xa282ead8U;

/// Returns a masked representation of crc so that storing the CRC inside a
/// buffer that is itself checksummed remains safe.
inline uint32_t Mask(uint32_t crc) {
  return ((crc >> 15) | (crc << 17)) + kMaskDelta;
}

/// Returns the original CRC given a masked value produced by Mask().
inline uint32_t Unmask(uint32_t masked_crc) {
  uint32_t rot = masked_crc - kMaskDelta;
  return (rot >> 17) | (rot << 15);
}

}  // namespace forge::crc32c

#endif  // FORGE_UTIL_CRC32C_H_
