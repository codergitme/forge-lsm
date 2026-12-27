#ifndef FORGE_SSTABLE_TABLE_H_
#define FORGE_SSTABLE_TABLE_H_

#include <cstdint>
#include <memory>
#include <string_view>

#include "forge/options.h"
#include "forge/status.h"

namespace forge {

class Iterator;
class RandomAccessFile;

/// Immutable reader for an SSTable file produced by TableBuilder.
///
/// Safe for concurrent access from multiple threads without external
/// synchronization.
class Table {
 public:
  /// Opens the table stored in bytes `[0, file_size)` of `file`.
  /// Does not take ownership of `file`; `file` must remain alive while
  /// the returned Table is in use.
  static Status Open(const Options& options, RandomAccessFile* file,
                     uint64_t file_size, std::unique_ptr<Table>* table);

  ~Table();

  Table(const Table&) = delete;
  Table& operator=(const Table&) = delete;

  /// Returns a new iterator over the internal key/value entries of the table.
  Iterator* NewIterator(const ReadOptions& options) const;

  /// Returns the approximate byte offset in the file where data for `key`
  /// begins (or `file_size` if `key` sorts after all entries).
  uint64_t ApproximateOffsetOf(std::string_view key) const;

  /// Looks up the first entry >= `key` (an internal key). If the Bloom filter
  /// indicates a potential match and the entry is found, invokes
  /// `handle_result(arg, found_key, found_value)`.
  Status InternalGet(const ReadOptions& options, std::string_view key,
                     void* arg,
                     void (*handle_result)(void* arg, std::string_view k,
                                           std::string_view v));

 private:
  struct Rep;

  explicit Table(std::unique_ptr<Rep> rep);

  static Iterator* BlockReader(void* arg, const ReadOptions& options,
                               std::string_view index_value);

  void ReadMeta(const class Footer& footer);
  void ReadFilter(std::string_view filter_handle_value);

  std::unique_ptr<Rep> rep_;
};

}  // namespace forge

#endif  // FORGE_SSTABLE_TABLE_H_
