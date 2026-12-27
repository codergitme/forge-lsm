#ifndef FORGE_OPTIONS_H_
#define FORGE_OPTIONS_H_

#include <cstddef>
#include <cstdint>
#include <memory>

namespace forge {

class Cache;
class FilterPolicy;
class Snapshot;

/// Compression algorithms supported for SSTable data blocks.
enum class CompressionType : uint8_t {
  kNoCompression = 0,
  kSnappyCompression = 1,
};

/// Configuration options governing database creation, storage layout, and
/// background compaction behavior.
struct Options {
  /// If true, create the database directory if it does not already exist.
  bool create_if_missing = false;

  /// If true, return an error if the database already exists.
  bool error_if_exists = false;

  /// If true, perform aggressive consistency checks on reads and recovery.
  bool paranoid_checks = false;

  /// Amount of data to accumulate in the memtable before flushing to L0.
  /// Default: 4 MiB.
  size_t write_buffer_size = 4 * 1024 * 1024;

  /// Maximum number of open SSTable files kept in the table cache.
  int max_open_files = 1000;

  /// Approximate size of uncompressed user data per SSTable data block.
  /// Default: 4 KiB.
  size_t block_size = 4 * 1024;

  /// Number of keys between restart points for delta-encoding inside blocks.
  int block_restart_interval = 16;

  /// Target bits per key for the default Bloom filter policy (0 disables).
  int bloom_bits_per_key = 10;

  /// Capacity of the default shared LRU block cache in bytes (0 disables).
  /// Default: 8 MiB.
  size_t block_cache_capacity = 8 * 1024 * 1024;

  /// Optional caller-supplied block cache. If null and block_cache_capacity > 0,
  /// the engine creates an internal LRU cache.
  std::shared_ptr<Cache> block_cache;

  /// Optional caller-supplied filter policy. If null and bloom_bits_per_key > 0,
  /// the engine creates a Bloom filter policy.
  std::shared_ptr<const FilterPolicy> filter_policy;

  /// Total number of LSM levels (L0 .. max_levels - 1).
  int max_levels = 7;

  /// Number of L0 SSTables that triggers background compaction into L1.
  int l0_compaction_trigger = 4;

  /// Number of L0 SSTables that triggers soft write slowdown.
  int l0_slowdown_writes_trigger = 8;

  /// Number of L0 SSTables that stalls writes until compaction catches up.
  int l0_stop_writes_trigger = 12;

  /// Size multiplier between adjacent levels (L(n+1) = L(n) * multiplier).
  int level_size_multiplier = 10;

  /// Target file size for SSTables at L1 (bytes). Default: 2 MiB.
  size_t target_file_size_base = 2 * 1024 * 1024;

  /// Target total bytes for level 1. Default: 10 MiB.
  size_t max_bytes_for_level_base = 10 * 1024 * 1024;

  /// Compression type for SSTable blocks.
  CompressionType compression = CompressionType::kNoCompression;
};

/// Per-read options for Get() and NewIterator().
struct ReadOptions {
  /// If true, verify CRC32C checksums on every block read from disk.
  bool verify_checksums = false;

  /// If true, cache blocks read during this operation in the block cache.
  /// Set to false for large sequential scans to avoid cache thrashing.
  bool fill_cache = true;

  /// If non-null, read as of this snapshot. Otherwise read the latest state.
  const Snapshot* snapshot = nullptr;
};

/// Per-write options for Put(), Delete(), and Write().
struct WriteOptions {
  /// If true, fsync() the write-ahead log before returning from the write.
  bool sync = false;
};

}  // namespace forge

#endif  // FORGE_OPTIONS_H_
