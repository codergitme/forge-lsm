#ifndef FORGE_SSTABLE_FILTER_BLOCK_H_
#define FORGE_SSTABLE_FILTER_BLOCK_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace forge {

class FilterPolicy;

/// Constructs a filter block covering all data blocks in an SSTable.
///
/// One filter is generated for each 2 KiB range of data-block offsets.
/// Wire format:
///   filter[0] ... filter[N-1]
///   offset[0] ... offset[N-1]   (uint32_t LE, byte offset into filter block)
///   array_offset                (uint32_t LE, start of offset array)
///   base_lg                     (uint8_t, log2(filter base), currently 11)
class FilterBlockBuilder {
 public:
  explicit FilterBlockBuilder(const FilterPolicy* policy);

  FilterBlockBuilder(const FilterBlockBuilder&) = delete;
  FilterBlockBuilder& operator=(const FilterBlockBuilder&) = delete;

  /// Signals the beginning of a new data block at `block_offset`.
  void StartBlock(uint64_t block_offset);

  /// Records `key` for inclusion in the current filter.
  void AddKey(std::string_view key);

  /// Finalizes the filter block and returns a view over its contents.
  std::string_view Finish();

 private:
  void GenerateFilter();

  const FilterPolicy* policy_;
  std::string keys_;              // Flattened key contents.
  std::vector<size_t> start_;     // Starting index in keys_ of each key.
  std::string result_;            // Filter data computed so far.
  std::vector<std::string_view> tmp_keys_;
  std::vector<uint32_t> filter_offsets_;
};

/// Reads filter blocks produced by FilterBlockBuilder.
class FilterBlockReader {
 public:
  /// `contents` must remain valid for the lifetime of this reader.
  FilterBlockReader(const FilterPolicy* policy, std::string_view contents);

  /// Returns true if `key` may be present in the data block starting at
  /// `block_offset`.
  bool KeyMayMatch(uint64_t block_offset, std::string_view key);

 private:
  const FilterPolicy* policy_;
  const char* data_ = nullptr;    // Start of filter data.
  const char* offset_ = nullptr;  // Start of offset array.
  size_t num_ = 0;                // Number of entries in offset array.
  size_t base_lg_ = 0;            // Encoding parameter (log2(base)).
};

}  // namespace forge

#endif  // FORGE_SSTABLE_FILTER_BLOCK_H_
