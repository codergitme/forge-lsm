#ifndef FORGE_SSTABLE_TABLE_CACHE_H_
#define FORGE_SSTABLE_TABLE_CACHE_H_

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "forge/cache.h"
#include "forge/options.h"
#include "forge/status.h"

namespace forge {

class Iterator;
class Table;

/// Thread-safe LRU cache mapping SSTable file numbers to open file handles
/// and parsed Table instances.
class TableCache {
 public:
  TableCache(const std::string& dbname, const Options& options, int entries);
  ~TableCache();

  TableCache(const TableCache&) = delete;
  TableCache& operator=(const TableCache&) = delete;

  /// Returns an iterator for the specified table file. If `tableptr` is
  /// non-null, `*tableptr` is set to the underlying Table (or nullptr if
  /// opening failed). The returned iterator keeps the cache entry pinned
  /// until destroyed.
  Iterator* NewIterator(const ReadOptions& options, uint64_t file_number,
                        uint64_t file_size, Table** tableptr = nullptr);

  /// Performs a point lookup for internal key `k` inside the specified table.
  Status Get(const ReadOptions& options, uint64_t file_number,
             uint64_t file_size, std::string_view k, void* arg,
             void (*handle_result)(void* arg, std::string_view k,
                                   std::string_view v));

  /// Evicts any cached entry for `file_number`.
  void Evict(uint64_t file_number);

 private:
  Status FindTable(uint64_t file_number, uint64_t file_size,
                   Cache::Handle** handle);

  const std::string dbname_;
  const Options& options_;
  std::shared_ptr<Cache> cache_;
};

}  // namespace forge

#endif  // FORGE_SSTABLE_TABLE_CACHE_H_
