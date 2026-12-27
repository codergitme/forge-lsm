#ifndef FORGE_SSTABLE_BLOCK_BUILDER_H_
#define FORGE_SSTABLE_BLOCK_BUILDER_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace forge {

/// Builds a prefix-compressed sorted key/value block with periodic restart
/// points for binary search.
///
/// Format:
///   entry[0..M-1]:
///     shared_bytes:     varint32
///     unshared_bytes:   varint32
///     value_length:     varint32
///     key_delta:        char[unshared_bytes]
///     value:            char[value_length]
///   restarts:           uint32_t[num_restarts] (little-endian)
///   num_restarts:       uint32_t (little-endian)
class BlockBuilder {
 public:
  explicit BlockBuilder(int block_restart_interval);

  BlockBuilder(const BlockBuilder&) = delete;
  BlockBuilder& operator=(const BlockBuilder&) = delete;

  /// Clears all buffered entries and resets builder state.
  void Reset();

  /// Appends `(key, value)` to the block.
  /// REQUIRES: Finish() has not been called since the last Reset().
  /// REQUIRES: `key` is strictly greater than any previously added key.
  void Add(std::string_view key, std::string_view value);

  /// Finalizes the block by appending the restart array and returns a view
  /// over the finished block bytes. Valid until the next Reset().
  std::string_view Finish();

  /// Returns an estimate of the current (uncompressed) size of the block.
  size_t CurrentSizeEstimate() const;

  /// Returns true if no entries have been added since the last Reset().
  bool empty() const { return buffer_.empty(); }

 private:
  int block_restart_interval_;
  std::string buffer_;
  std::vector<uint32_t> restarts_;
  int counter_ = 0;
  bool finished_ = false;
  std::string last_key_;
};

}  // namespace forge

#endif  // FORGE_SSTABLE_BLOCK_BUILDER_H_
