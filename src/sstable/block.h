#ifndef FORGE_SSTABLE_BLOCK_H_
#define FORGE_SSTABLE_BLOCK_H_

#include <cstddef>
#include <cstdint>

#include "sstable/format.h"

namespace forge {

class InternalKeyComparator;
class Iterator;

/// Immutable reader for a prefix-compressed block produced by BlockBuilder.
class Block {
 public:
  /// Initializes the block with the contents returned by ReadBlock().
  /// Takes ownership of `contents.data.data()` if `contents.heap_allocated`.
  explicit Block(const BlockContents& contents);
  ~Block();

  Block(const Block&) = delete;
  Block& operator=(const Block&) = delete;

  size_t size() const { return size_; }

  /// Returns a bidirectional iterator over the entries in this block.
  /// If `comparator` is nullptr, keys are compared bytewise (e.g. for
  /// metaindex blocks). Otherwise `comparator->Compare` is used.
  Iterator* NewIterator(const InternalKeyComparator* comparator);

 private:
  class Iter;

  uint32_t NumRestarts() const;

  const char* data_;
  size_t size_;
  uint32_t restart_offset_;
  bool owned_;
};

}  // namespace forge

#endif  // FORGE_SSTABLE_BLOCK_H_
