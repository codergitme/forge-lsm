#ifndef FORGE_WAL_LOG_FORMAT_H_
#define FORGE_WAL_LOG_FORMAT_H_

#include <cstddef>
#include <cstdint>

namespace forge::wal {

/// Physical record types stored in Write-Ahead Log (WAL) blocks.
enum RecordType : uint8_t {
  // Zero is reserved for preallocated files.
  kZeroType = 0,

  kFullType = 1,

  // For fragments.
  kFirstType = 2,
  kMiddleType = 3,
  kLastType = 4,
};

static constexpr int kMaxRecordType = kLastType;

/// Fixed size of each WAL block in bytes (32 KiB).
static constexpr size_t kBlockSize = 32768;

/// Header layout: checksum (4 bytes) | length (2 bytes) | type (1 byte).
static constexpr size_t kHeaderSize = 4 + 2 + 1;

}  // namespace forge::wal

#endif  // FORGE_WAL_LOG_FORMAT_H_
