#ifndef FORGE_WAL_LOG_READER_H_
#define FORGE_WAL_LOG_READER_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "forge/status.h"
#include "wal/log_format.h"

namespace forge {

class SequentialFile;

namespace wal {

/// Reads logical records from a Write-Ahead Log file.
///
/// Supports CRC32C verification, corruption reporting, initial offset seeking,
/// and clean handling of EOF and truncated trailing records for crash recovery.
class Reader {
 public:
  /// Callback interface for reporting corruption or dropped bytes.
  class Reporter {
   public:
    virtual ~Reporter() = default;

    /// Called when `bytes` bytes are dropped due to corruption or framing
    /// errors described by `status`.
    virtual void Corruption(size_t bytes, const Status& status) = 0;
  };

  /// Creates a reader that reads records from `*file`.
  ///
  /// `*file` and `*reporter` (if non-null) must remain live while this Reader
  /// is in use. If `checksum` is true, verify record CRC32C checksums.
  /// Only records starting at or after `initial_offset` are returned.
  Reader(SequentialFile* file, Reporter* reporter, bool checksum,
         uint64_t initial_offset);

  ~Reader();

  Reader(const Reader&) = delete;
  Reader& operator=(const Reader&) = delete;

  /// Reads the next record into `*record`. Returns true if a record was read
  /// successfully, or false on EOF.
  ///
  /// `*scratch` is used as temporary storage for fragmented records; the data
  /// referenced by `*record` remains valid until the next call to ReadRecord().
  bool ReadRecord(std::string_view* record, std::string* scratch);

  /// Returns the physical file offset of the last record returned by
  /// ReadRecord(). Undefined before the first call to ReadRecord().
  uint64_t LastRecordOffset() const { return last_record_offset_; }

 private:
  // Special return values from ReadPhysicalRecord() in addition to RecordType.
  enum : unsigned int {
    kEof = kMaxRecordType + 1,
    // Returned for invalid or skipped physical records (corrupt checksum,
    // invalid length, or record starting before initial_offset_).
    kBadRecord = kMaxRecordType + 2,
  };

  // Skips forward to the first block boundary containing or following
  // initial_offset_.
  bool SkipToInitialBlock();

  // Reads a single physical record from the current block (advancing to the
  // next block as needed).
  unsigned int ReadPhysicalRecord(std::string_view* result);

  // Reports dropped bytes to the reporter, if one is configured.
  void ReportCorruption(uint64_t bytes, const char* reason);
  void ReportDrop(uint64_t bytes, const Status& reason);

  SequentialFile* const file_;
  Reporter* const reporter_;
  const bool checksum_;
  char* const backing_store_;
  std::string_view buffer_;
  bool eof_;  // Last Read() returned fewer than kBlockSize bytes.

  // Physical file offset of the last record returned by ReadRecord().
  uint64_t last_record_offset_;
  // Physical file offset immediately past the end of buffer_.
  uint64_t end_of_buffer_offset_;

  // Initial offset at which to start returning records.
  const uint64_t initial_offset_;

  // True if we are resynchronizing after a seek (initial_offset_ > 0).
  // In this mode, kMiddleType and kLastType records are silently skipped.
  bool resyncing_;
};

}  // namespace wal
}  // namespace forge

#endif  // FORGE_WAL_LOG_READER_H_
