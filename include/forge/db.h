#ifndef FORGE_DB_H_
#define FORGE_DB_H_

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "forge/iterator.h"
#include "forge/options.h"
#include "forge/snapshot.h"
#include "forge/status.h"
#include "forge/write_batch.h"

namespace forge {

/// Half-open key range [start, limit) used for size estimates and compactions.
struct Range {
  std::string_view start;
  std::string_view limit;

  Range() = default;
  Range(std::string_view s, std::string_view l) : start(s), limit(l) {}
};

/// Persistent ordered key-value store backed by an LSM-tree.
///
/// Safe for concurrent access from multiple threads without external locking.
class DB {
 public:
  /// Opens the database stored at directory `name`. On success, stores a heap-
  /// allocated DB handle in `*dbptr` and returns Status::OK().
  static Status Open(const Options& options, const std::string& name,
                     DB** dbptr);

  /// Convenience overload returning a std::unique_ptr<DB>.
  static Status Open(const Options& options, const std::string& name,
                     std::unique_ptr<DB>* dbptr);

  DB() = default;
  virtual ~DB() = default;

  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;

  /// Sets the database entry for `key` to `value`.
  virtual Status Put(const WriteOptions& options, std::string_view key,
                     std::string_view value) = 0;

  /// Removes the database entry (if any) for `key`.
  virtual Status Delete(const WriteOptions& options, std::string_view key) = 0;

  /// Applies an atomic batch of updates to the database.
  virtual Status Write(const WriteOptions& options, WriteBatch* updates) = 0;

  /// Looks up `key`. If found, stores the value in `*value` and returns OK.
  /// If absent, returns a Status where IsNotFound() is true.
  virtual Status Get(const ReadOptions& options, std::string_view key,
                     std::string* value) = 0;

  /// Returns a caller-owned iterator over the contents of the database.
  /// The caller must delete the iterator before closing the database.
  virtual Iterator* NewIterator(const ReadOptions& options) = 0;

  /// Returns a handle to the current database state. Callers must eventually
  /// pass it to ReleaseSnapshot().
  virtual const Snapshot* GetSnapshot() = 0;

  /// Releases a snapshot previously acquired from GetSnapshot().
  virtual void ReleaseSnapshot(const Snapshot* snapshot) = 0;

  /// Queries diagnostic properties (e.g. "forge.num-files-at-level<N>",
  /// "forge.stats", "forge.sstables", "forge.approximate-memory-usage").
  virtual bool GetProperty(std::string_view property, std::string* value) = 0;

  /// Estimates the approximate on-disk bytes used by each range in `ranges`.
  virtual void ApproximateSizes(const Range* ranges, int n,
                                uint64_t* sizes) = 0;

  /// Forces compaction of the key range [*begin, *end]. A null pointer
  /// represents an unbounded endpoint.
  virtual void CompactRange(const std::string_view* begin,
                            const std::string_view* end) = 0;

  /// Flushes the current active memtable to an L0 SSTable on disk.
  virtual Status Flush() = 0;
};

/// Destroys all files belonging to the database at `name`.
Status DestroyDB(const std::string& name, const Options& options);

}  // namespace forge

#endif  // FORGE_DB_H_
