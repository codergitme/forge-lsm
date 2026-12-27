#ifndef FORGE_SSTABLE_TABLE_BUILDER_H_
#define FORGE_SSTABLE_TABLE_BUILDER_H_

#include <cstdint>
#include <memory>
#include <string_view>

#include "forge/options.h"
#include "forge/status.h"

namespace forge {

class BlockHandle;
class WritableFile;

/// Builds a sorted, immutable SSTable file containing data blocks, an optional
/// Bloom filter block, a metaindex block, an index block, and a footer.
///
/// Keys passed to Add() must be encoded internal keys sorted according to
/// InternalKeyComparator.
class TableBuilder {
 public:
  /// Creates a builder that writes the table contents to `file`.
  /// Does not take ownership of `file`.
  TableBuilder(const Options& options, WritableFile* file);
  ~TableBuilder();

  TableBuilder(const TableBuilder&) = delete;
  TableBuilder& operator=(const TableBuilder&) = delete;

  /// Adds `(key, value)` to the table being built.
  /// REQUIRES: Finish() and Abandon() have not been called.
  /// REQUIRES: `key` is strictly greater than any previously added key.
  void Add(std::string_view key, std::string_view value);

  /// Flushes any buffered key/value pairs into a new data block on disk.
  void Flush();

  /// Finishes building the table by writing the filter, metaindex, index
  /// blocks, and footer. Does not close `file`.
  Status Finish();

  /// Indicates that the contents of this builder should be abandoned.
  void Abandon();

  /// Number of calls to Add() so far.
  uint64_t NumEntries() const;

  /// Size in bytes of the table file written so far.
  uint64_t FileSize() const;

  /// Returns non-OK iff an error has occurred.
  Status status() const;

 private:
  struct Rep;

  bool ok() const { return status().ok(); }
  void WriteBlock(class BlockBuilder* block, BlockHandle* handle);
  void WriteRawBlock(std::string_view block_contents,
                     CompressionType type,
                     BlockHandle* handle);

  std::unique_ptr<Rep> rep_;
};

}  // namespace forge

#endif  // FORGE_SSTABLE_TABLE_BUILDER_H_
