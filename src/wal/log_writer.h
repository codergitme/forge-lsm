#ifndef FORGE_WAL_LOG_WRITER_H_
#define FORGE_WAL_LOG_WRITER_H_

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "forge/status.h"
#include "wal/log_format.h"

namespace forge {

class WritableFile;

namespace wal {

/// Appends length-prefixed, CRC32C-protected records into 32 KiB blocks.
///
/// Requires external synchronization for concurrent access.
class Writer {
 public:
  /// Creates a writer that appends to `*dest`, which must be initially empty
  /// and must remain live while this Writer is in use.
  explicit Writer(WritableFile* dest);

  /// Creates a writer that appends to `*dest`, which has initial length
  /// `dest_length`. `*dest` must remain live while this Writer is in use.
  Writer(WritableFile* dest, uint64_t dest_length);

  ~Writer() = default;

  Writer(const Writer&) = delete;
  Writer& operator=(const Writer&) = delete;

  /// Appends a logical record to the log, fragmenting across block boundaries
  /// as needed.
  Status AddRecord(std::string_view slice);

 private:
  Status EmitPhysicalRecord(RecordType type, const char* ptr, size_t length);

  WritableFile* dest_;
  size_t block_offset_;  // Current offset in the active 32 KiB block.

  // Precomputed CRC32C values for each supported record type.
  uint32_t type_crc_[kMaxRecordType + 1];
};

}  // namespace wal
}  // namespace forge

#endif  // FORGE_WAL_LOG_WRITER_H_
