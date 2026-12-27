#ifndef FORGE_UTIL_HASH_H_
#define FORGE_UTIL_HASH_H_

#include <cstddef>
#include <cstdint>

namespace forge {

/// Fast non-cryptographic 32-bit hash (Murmur-inspired, LevelDB-compatible).
uint32_t Hash(const char* data, size_t n, uint32_t seed);

}  // namespace forge

#endif  // FORGE_UTIL_HASH_H_
