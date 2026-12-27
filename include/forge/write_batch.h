#ifndef FORGE_WRITE_BATCH_H_
#define FORGE_WRITE_BATCH_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "forge/status.h"

namespace forge {

/// Atomic batch of Put and Delete mutations applied together via DB::Write().
///
/// Binary layout of `rep_`:
///   [0..7]   uint64_t sequence number (little-endian)
///   [8..11]  uint32_t entry count (little-endian)
///   [12..]   records:
///              kValue (0x1)    | varint32(klen) | key | varint32(vlen) | value
///              kDeletion (0x0) | varint32(klen) | key
class WriteBatch {
 public:
  /// Callback interface invoked for each record during Iterate().
  class Handler {
   public:
    virtual ~Handler() = default;
    virtual void Put(std::string_view key, std::string_view value) = 0;
    virtual void Delete(std::string_view key) = 0;
  };

  WriteBatch();
  ~WriteBatch() = default;

  WriteBatch(const WriteBatch&) = default;
  WriteBatch& operator=(const WriteBatch&) = default;
  WriteBatch(WriteBatch&&) noexcept = default;
  WriteBatch& operator=(WriteBatch&&) noexcept = default;

  /// Records a key-value insertion/overwrite in the batch.
  void Put(std::string_view key, std::string_view value);

  /// Records a deletion tombstone for `key` in the batch.
  void Delete(std::string_view key);

  /// Removes all buffered operations from this batch.
  void Clear();

  /// Appends all operations from `source` to the end of this batch.
  void Append(const WriteBatch& source);

  /// Returns the approximate encoded size of this batch in bytes.
  size_t ApproximateSize() const noexcept;

  /// Returns the number of Put/Delete entries in this batch.
  uint32_t Count() const noexcept;

  /// Replays every entry in this batch into `handler`.
  Status Iterate(Handler* handler) const;

  /// Returns the raw serialized representation (suitable for WAL logging).
  std::string_view Contents() const noexcept { return rep_; }

  /// Replaces the raw serialized representation.
  void SetContents(std::string_view contents);

  /// Returns the sequence number stored in the batch header.
  uint64_t Sequence() const noexcept;

  /// Sets the sequence number stored in the batch header.
  void SetSequence(uint64_t seq) noexcept;

  /// Byte size of the fixed header (8-byte sequence + 4-byte count).
  static constexpr size_t kHeaderSize = 12;

 private:
  void SetCount(uint32_t count) noexcept;

  std::string rep_;
};

}  // namespace forge

#endif  // FORGE_WRITE_BATCH_H_
