#ifndef FORGE_SSTABLE_FORMAT_H_
#define FORGE_SSTABLE_FORMAT_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "forge/options.h"
#include "forge/status.h"
#include "util/env.h"

namespace forge {

class RandomAccessFile;

/// Pointer to the extent of a block stored inside an SSTable file.
class BlockHandle {
 public:
  /// Maximum encoded length of a BlockHandle (two varint64s).
  static constexpr size_t kMaxEncodedLength = 10 + 10;

  BlockHandle() = default;
  BlockHandle(uint64_t offset, uint64_t size) : offset_(offset), size_(size) {}

  uint64_t offset() const { return offset_; }
  void set_offset(uint64_t offset) { offset_ = offset; }

  uint64_t size() const { return size_; }
  void set_size(uint64_t size) { size_ = size; }

  void EncodeTo(std::string* dst) const;
  Status DecodeFrom(std::string_view* input);

 private:
  uint64_t offset_ = ~uint64_t{0};
  uint64_t size_ = ~uint64_t{0};
};

/// Encoded footer located at the very end of every SSTable file.
///
/// Format:
///   metaindex_handle (varint64 offset + varint64 size, zero-padded)
///   index_handle     (varint64 offset + varint64 size, zero-padded)
///   padding to 2 * BlockHandle::kMaxEncodedLength bytes
///   magic            (fixed64 little-endian kTableMagicNumber)
class Footer {
 public:
  static constexpr size_t kEncodedLength = 2 * BlockHandle::kMaxEncodedLength + 8;

  Footer() = default;

  const BlockHandle& metaindex_handle() const { return metaindex_handle_; }
  void set_metaindex_handle(const BlockHandle& h) { metaindex_handle_ = h; }

  const BlockHandle& index_handle() const { return index_handle_; }
  void set_index_handle(const BlockHandle& h) { index_handle_ = h; }

  void EncodeTo(std::string* dst) const;
  Status DecodeFrom(std::string_view* input);

 private:
  BlockHandle metaindex_handle_;
  BlockHandle index_handle_;
};

/// ASCII "forgelsm" encoded as a 64-bit integer.
static constexpr uint64_t kTableMagicNumber = 0x666f7267656c736dULL;

/// 1-byte compression type + 4-byte masked CRC32C checksum.
static constexpr size_t kBlockTrailerSize = 5;

/// Raw contents returned by ReadBlock().
struct BlockContents {
  std::string_view data;
  bool cachable = false;
  bool heap_allocated = false;
};

/// Reads the block identified by `handle` from `file` into `*result`.
/// Verifies the trailing CRC32C if `options.verify_checksums` is true.
Status ReadBlock(RandomAccessFile* file, const ReadOptions& options,
                 const BlockHandle& handle, BlockContents* result);

}  // namespace forge

#endif  // FORGE_SSTABLE_FORMAT_H_
